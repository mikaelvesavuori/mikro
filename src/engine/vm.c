#include "vm.h"
#include "gc.h"
#include "host.h"
#include "value.h"
#include "object.h"
#include "regex.h"
#include "native-lengths.h" /* the resident spec-length table */
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <unistd.h>
#include "vm-internal.h" /* Frame/MHandler/MCheckpoint/MSuspend/MGenerator */

/* the runtime/io faces the engine reaches — declared locally so vm.c
 * needs no runtime/io includes (the engine's layering law; the
 * canonical prototypes live in modules.h / loop.h / eventsource.h) */
void m_module_namespaces_init(VM* vm);
uint32_t m_module_count(void);
MValue m_module_namespace(int idx);
void m_loop_run(VM* vm);
void m_eventsource_set_tick_value(MValue tickFn);


/* retPc sentinels (CALL_BOUNDARY / YIELD_BOUNDARY / FRAMES_MAX /
 * HANDLERS_MAX) live in vm-internal.h — the suspension machinery in
 * vm-async.c shares them. ARRAY_MAX_LEN lives in object.h (the
 * descriptor tier shares it) */

/* MThisCell — a derived-class constructor invocation's this-binding home.
 * Per spec the ctor's Function Environment Record is shared with every
 * lexical arrow inside it: its [[ThisValue]]/[[ThisBindingStatus]] mutate
 * as one (an arrow's super() binds the ctor's this; a second bind from
 * anywhere throws after running the parent). `binding` holds the
 * uninitialized sentinel until the first super(); `host` carries the ctor
 * MFn as a traced value — late arrows keep the fn (and its FnProp, the
 * side-table) alive after the class and invocation are both gone. */
struct MThisCell {
    GcNode gc;
    MValue binding;
    MValue host;
};


/*
 * MUpvalue — the capture cell. Open: points at an absolute stack slot of
 * the frame that created the closure, so mutation is shared between all
 * closures over that slot. Closed: the owning frame returned, and the
 * value has been copied into the cell, which is owned by the closures.
 * Resumable frames (async/generators) suspend through these same
 * cells.
 */

/* — the private-name brand tier (deviations §32) —
 * ECMA-262 mints the PrivateNames of a class evaluation fresh for
 * that evaluation: two evaluations of one class expression declare
 * distinct brands, so instances of one cannot touch the other's
 * private slots. The declaration-site id emitted in the bytecode
 * (Program.privIdCounter — one per source site, program-global) is a
 * declaration ordinal only; at class-evaluation time OP_MINT_BRAND
 * mints a BrandNode and assigns every element a fresh runtime id
 * from vm->privBrandCounter. The runtime hidden key encodes the
 * runtime id (\x01<rtId> / \x02<rtId> / \x03<rtId>), so per-evaluation
 * brands are distinct everywhere without touching the byte-wire
 * format. The parent link chains the lexically enclosing evaluations
 * (nested classes, or a class minted inside an outer evaluation's
 * frame), mirroring the compile-time PrivTable parent chain; the
 * private-op resolution walks it nearest-first. Nodes are immutable
 * after mint and hold no MValues (only counts and ids), so the GC
 * never sees them; they are heap-allocated and never freed —
 * bounded by the number of private elements per class evaluation,
 * same leak policy as the engine's other immortal tables (the
 * program's fn table among them). */
struct BrandNode {
    BrandNode* parent;
    uint32_t count;
    uint32_t declPids[]; /* [declPid0, rtId0, declPid1, rtId1, ...] */
};


const char* m_fn_name(MFn* f) { return f ? f->name : ""; }
/* the VM-layer arity law, exported for the fn intrinsic-record seed in
 * the defineProperty path (the intrinsic own records exist at closure
 * creation; an own-record redefine must merge onto them) */
double m_fn_length_value(VM* vm, MFn* f);


/* function-valued classes: prototypes + statics on function values.
 * FnProp itself is defined in vm.h; set_prop (above) attaches records. */
FnProp* fnprops_find(MFn* f);
FnProp* m_fnprops_attach(VM* vm, MFn* f);

void push(VM* vm, MValue v) {
    if (vm->sp >= STACK_MAX) m_fatal("stack overflow (locals + temporaries)");
    vm->stack[vm->sp++] = v;
}

static inline MValue pop(VM* vm) {
    if (vm->sp == 0) m_fatal("stack underflow");
    return vm->stack[--vm->sp];
}

static inline void push_bool(VM* vm, int b) { push(vm, b ? M_TRUE : M_FALSE); }

static inline MValue peek(VM* vm, uint32_t down) {
    if (vm->sp <= down) m_fatal("stack underflow in peek");
    return vm->stack[vm->sp - 1 - down];
}

static inline MValue local(VM* vm, uint32_t slot) {
    uint32_t abs = vm->base + slot;
    if (abs >= vm->sp) m_fatal("corrupt bytecode: local slot out of range");
    return vm->stack[abs];
}

/* — upvalue cells — */

static MUpvalue* capture_upvalue(VM* vm, uint32_t abs) {
    for (MUpvalue* u = vm->openUpvalues; u; u = u->next)
        if (u->abs == abs) return u; /* canonical: one cell per slot */
    MUpvalue* u = gc_alloc(GC_UPVALUE, sizeof(MUpvalue));
    u->next = vm->openUpvalues;
    u->open = 1;
    u->abs = abs;
    u->val = M_UNDEFINED;
    vm->openUpvalues = u;
    return u;
}

void close_upvalues(VM* vm, uint32_t fromAbs) {
    MUpvalue** link = &vm->openUpvalues;
    while (*link) {
        MUpvalue* u = *link;
        if (u->abs >= fromAbs) {
            u->val = vm->stack[u->abs];
            u->open = 0;
            *link = u->next;
        } else {
            link = &u->next;
        }
    }
}

static MValue upvalue_get(VM* vm, MUpvalue* cell) {
    return cell->open ? vm->stack[cell->abs] : cell->val;
}

static void upvalue_set(VM* vm, MUpvalue* cell, MValue v) {
    if (cell->open)
        vm->stack[cell->abs] = v;
    else
        cell->val = v;
}


/* — GC integration (gc.h): closure/cell tracing + the VM root set.
 *
 * Safe points are the post-callback boundaries (loop.c) and whole-exec
 * completions — never inside a native frame. The fn marker splits
 * natives (lazy-minted, cached forever, never registry nodes: skip) from
 * closures and bound trampolines (collector nodes). */

/* the typed-array tier: the abstract %TypedArray% intrinsic
 * and its shared prototype — set once by the init-time pre-pass below,
 * read by the exec arms (instanceof) forever after */
MFn* sTaIntrinsic;
MObject* sTaSharedProto;
MObject* sIterProtos[4]; /* Array/Set/Map/String Iterator */
MObject* sRegExpIterProto; /* %RegExpStringIteratorPrototype%  */
MObject* sIteratorBaseProto; /* %IteratorPrototype% — node chains
   every built-in iterator proto to it, itself tagged "Iterator" */
MObject* sAsyncIteratorBaseProto; /* %AsyncIteratorPrototype% — the async twin:
   ordinary object, own Symbol.asyncIterator, chains to %Object.prototype% (node probe) */
MObject* sIteratorHelperProto; /* %IteratorHelperPrototype% */
MObject* sWrapForValidIterProto; /* %WrapForValidIteratorPrototype% */

MValue sym_boot_symbol(VM* vm, const char* name); /* fwd: defined with
    the other well-known resolvers below */
/* The memoized %IteratorPrototype%: created once, tagged later (the
 * ES2025 surface block plants @@toStringTag after @@iterator — node's
 * symbol order). Everything iterator-flavoured chains to this object;
 * it is not a global. */
MObject* iter_base_proto_create(VM* vm) {
    (void)vm;
    if (sIteratorBaseProto) return sIteratorBaseProto;
    MObject* base = m_object_new();
    base->proto = m_object_proto_object();
    sIteratorBaseProto = base;
    return base;
}
MObject* m_iter_base_proto(void) { return sIteratorBaseProto; }
MObject* m_iter_helper_proto(void) { return sIteratorHelperProto; }
MObject* m_regexp_string_iter_proto(void) { return sRegExpIterProto; }
MObject* m_wrap_iter_proto(void) { return sWrapForValidIterProto; }
MObject* m_iter_proto_by_offset(uint32_t nextOffset) {
    switch (nextOffset) {
        case 1: case 12: case 13: return sIterProtos[0];
        case 3: case 8:          return sIterProtos[1];
        case 5: case 9: case 10: return sIterProtos[2];
        case 7:                  return sIterProtos[3];
        case 14: case 15: case 16: return sIterProtos[0]; /* ta iterators
           are Array iterators (spec: CreateArrayIterator) */
        default: return NULL;
    }
}

static VM* sGcVm; /* the single-VM runtime; the root enumerator's anchor */

void m_gc_vm_register(VM* vm) { sGcVm = vm; }

void m_gc_mark_fn_payload(void* payload) {
    MFn* f = payload;
    /* closures/trampolines push directly: gc_mark_any routes fn nodes
     * here, so recursion back through it would loop forever */
    if (f->boundTarget || !(f->idx & MFN_NATIVE)) gc_mark_node(payload);
    /* plain natives: permanent unregistered mallocs — skip */
}

static void trace_fn(void* self) {
    MFn* f = self;
    for (uint32_t i = 0; i < f->nUp; i++)
        if (f->up[i]) gc_mark_any(f->up[i]);
    if (f->lexThis) gc_mark_any(f->lexThis);
    gc_mark_v(f->thisv);
    gc_mark_v(f->home); /*  the [[HomeObject]] */
    if (f->boundTarget) {
        m_gc_mark_fn_payload(f->boundTarget); /* fn or native: both safe */
        gc_mark_v(f->boundThis);
        gc_mark_v(f->boundArgs);
    }
}

static void trace_upvalue(void* self) {
    MUpvalue* u = self;
    if (!u->open) gc_mark_v(u->val);
    /* open cells alias live stack slots — the stack roots cover them */
}

static void trace_thiscell(void* self) {
    MThisCell* c = self;
    gc_mark_v(c->binding);
    gc_mark_v(c->host);
}

/* the canonical Object.prototype carrier — set while the
 * Object global materializes (the ctor-global pass); null before.
 * Every plain literal and every kind-proto chain closes on it (node's
 * law: Object.getPrototypeOf({}) === Object.prototype) */
MObject* sObjectProtoObj = NULL;
MObject* m_object_proto_object(void) { return sObjectProtoObj; }
/* fwd: the Object-arm's surface planting calls it; defined later */
int native_in_segment(MRegId id, const char* name);

/* the boot intrinsic @@iterator values of the Array/String families —
 * captured in init_runtime at plant time, before any user code runs.
 * The destructuring fast lens compares against these: a replacement on
 * the instance/proto/intrinsic is never mistaken for the intrinsic. */
MValue sBootArrIter = M_UNDEFINED;
MValue sBootStrIter = M_UNDEFINED;


/* find a native by name within one registry segment; -1 if absent */
int native_in_segment(MRegId id, const char* name) {
    if (!sSegsInited) return -1;
    uint32_t n;
    const MNativeEntry* t = m_registry_table(id, &n);
    for (uint32_t i = 0; i < n; i++)
        if (strcmp(t[i].name, name) == 0) return (int)(sSegOff[id] + i);
    return -1;
}

/* the call-site name cache (rung 2): every pool constant is
 * one stable MString per textual name per unit, so a call site repeats
 * one pointer on every dynamic execution — and the registry is immutable
 * after boot, so a (name, segment) result can never go stale. Keys are
 * rooted (roots_vm): a cached name can never be freed and its address
 * recycled under a different string, which is the GC-address-reuse
 * hazard that forbids pointer-keyed side tables elsewhere — rooted keys
 * do not have that problem. misses cache too (slot value 0); the
 * rare len>=96 shape stays uncached — it cannot ride the bounded
 * ASCII buf.
 * This arm was measured at ~20 ns per method read (the linear
 * registry scan) against ~12 ns for the rest of the invoke path. */
#define NAME_CACHE 512 /* power of two: mask, not modulo */
static MValue sNameKey[NAME_CACHE];
static uint8_t sNameReg[NAME_CACHE];
static int32_t sNameLidx[NAME_CACHE]; /* segment-local idx+1; 0 = absent */

int native_in_segment_str(MRegId id, MString* key) {
    if (!sSegsInited) return -1;
    uint32_t h = (uint32_t)((uintptr_t)key >> 3); /* malloc alignment */
    h = (h ^ (uint32_t)id) * 2654435761u;
    h ^= h >> 13;
    uint32_t slot = h & (NAME_CACHE - 1);
    if (sNameKey[slot] == m_ptr_value(key) && sNameReg[slot] == id) {
        int32_t hit = sNameLidx[slot];
        return hit ? (int)(sSegOff[id] + (uint32_t)(hit - 1)) : -1;
    }
    char buf[96];
    if (key->len >= sizeof buf) return -1;
    for (uint32_t i = 0; i < key->len; i++) {
        if (key->units[i] >= 0x80) return -1;
        buf[i] = (char)key->units[i];
    }
    buf[key->len] = '\0';
    int idx = native_in_segment(id, buf);
    sNameKey[slot] = m_ptr_value(key);
    sNameReg[slot] = (uint8_t)id;
    sNameLidx[slot] = idx < 0 ? 0 : idx - (int32_t)sSegOff[id] + 1;
    return idx;
}

int is_native_call(MFn* f) { return (f->idx & MFN_NATIVE) != 0; }

/* Bound-fn trampolines: unwrap fn and splice its bound args into the
 * staged [callee, …args] shape on the stack. Collapse happens at bind()
 * time, so at most one hop. Returns the real target; *thisOut holds the
 * bound this (only meaningful when the input was a trampoline). */
static MFn* bound_unwrap(VM* vm, MFn* fn, uint32_t* argc, MValue* thisOut) {
    *thisOut = M_UNDEFINED;
    if (!fn->boundTarget) return fn;
    MFn* target = fn->boundTarget;
    if (m_is_arr(fn->boundArgs)) {
        MArray* a = m_as_arr(fn->boundArgs);
        uint32_t nBound = a->len;
        if (vm->sp + nBound > STACK_MAX)
            m_fatal("stack overflow (bound arguments)");
        uint32_t calleeSlot = vm->sp - *argc - 1;
        for (uint32_t i = *argc; i-- > 0;)
            vm->stack[calleeSlot + 1 + nBound + i] = vm->stack[calleeSlot + 1 + i];
        for (uint32_t i = 0; i < nBound; i++)
            vm->stack[calleeSlot + 1 + i] = a->items[i];
        vm->sp += nBound;
        *argc += nBound;
    }
    *thisOut = fn->boundThis;
    return target;
}

/* — the zero-argument CreateDynamicFunction mint's closure
 * factory: a fresh closure over one of the three synthetic "anonymous"
 * empty-body FnDefs appended by prog_append_family_mints (compile.c).
 * Called by the family constructor natives (kFnStratumNatives, host.c)
 * when argc == 0. The MFn is a real closure — dispatch, the
 * generator-family [[GetPrototypeOf]] faces, the per-fn .prototype own
 * mint, instanceof and the OP_NEW refusal (isGenerator) all ride the
 * ordinary paths. The toString span is the exact text V8 prints for
 * the mint ("function* anonymous(\n) {\n\n}" and the async flavors;
 * probed node 26). */
MValue m_family_mint(VM* vm, int family) {
    if (!vm->root) m_fatal("internal: family mint outside a program");
    uint32_t fnIdx = family == 0 ? vm->root->familyMintGen
                 : family == 1 ? vm->root->familyMintAsyncGen
                 : vm->root->familyMintAsync;
    if (fnIdx == 0xFFFFFFFFu || fnIdx >= vm->root->functionsCount)
        m_fatal("internal: family mint index");
    FnDef* def = &vm->root->functions[fnIdx];
    if (def->nUp != 0)
        m_fatal("internal: family mint def captures upvalues");
    MFn* fn = gc_alloc(GC_FN, sizeof(MFn) + sizeof(MUpvalue*));
    fn->name = def->name;
    fn->idx = fnIdx;
    fn->nUp = 0;
    fn->thisv = M_UNDEFINED;
    fn->lexThis = NULL;
    fn->boundTarget = NULL;
    fn->boundThis = M_UNDEFINED;
    fn->boundArgs = M_UNDEFINED;
    fn->home = M_UNDEFINED; /*  no [[HomeObject]] */
    fn->brands = NULL; /* tier (deviations §32): native-strata mints carry no brand chain */
    fn->level = 0;
    fn->natfn = NULL;
    static const char kGenSrc[] = "function* anonymous(\n) {\n\n}";
    static const char kGenAsyncSrc[] = "async function* anonymous(\n) {\n\n}";
    static const char kAsyncSrc[] = "async function anonymous(\n) {\n\n}";
    const char* s = def->isAsync
        ? (def->isGenerator ? kGenAsyncSrc : kAsyncSrc)
        : kGenSrc;
    fn->srcText = s;
    fn->srcStart = 0;
    fn->srcEnd = (uint32_t)strlen(s);
    return m_fn_value(fn);
}

/* mint a bound trampoline (named after the target) */
static MFn* bound_fn_mint(VM* vm, MFn* target, MValue boundThis, MValue boundArgs,
                          MValue boundNameV, int verbatim) {
    (void)vm;
    /* a collector node (boundTarget != null is the native-vs-trampoline
     * discriminator for the fn marker — see m_gc_mark_fn_payload) */
    MFn* t = gc_alloc(GC_FN, sizeof(MFn) + sizeof(MUpvalue*));
    t->home = M_UNDEFINED; /*  no [[HomeObject]] */
    t->brands = NULL; /* a bound trampoline carries no brand chain — unwrap yields the target */
    /* spec bind 12–14: the trampoline's name is "bound " + ToString(
     * Get(Target, "name")) — the Get runs through the ordinary path so
     * an own accessor/data shadows the intrinsic synthesis (a throwing
     * getter propagates, as bind demands). Node: a plain target
     * named fBound mints 'bound fBound'. malloc'd wire copy
     * (leaked at boot) */
    {
        MString* boundName = NULL;
        if (m_is_string(boundNameV)) boundName = m_as_string(boundNameV);
        char* tn = boundName ? m_str_utf8dup(boundName) : NULL;
        size_t tl = tn ? strlen(tn) : 0;
        char* nb;
        if (verbatim) {
            nb = malloc(tl + 1);
            if (!nb) m_fatal("out of memory");
            memcpy(nb, tn ? tn : "", tl + 1);
        } else {
            nb = malloc(6 + tl + 1);
            if (!nb) m_fatal("out of memory");
            memcpy(nb, "bound ", 6);
            if (tn) memcpy(nb + 6, tn, tl + 1);
            else nb[6] = '\0';
        }
        free(tn);
        t->name = nb;
    }
    t->idx = MFN_NATIVE | m_registry_offset(MREG_FN_BASE, 0);
    t->nUp = 0;
    t->thisv = M_UNDEFINED;
    t->lexThis = NULL; /* trace_fn walks it — uninit garbage is the
     gc.c misaligned-mark the sanitizer battery caught on lib.js */
    t->boundTarget = target;
    t->boundThis = boundThis;
    t->boundArgs = boundArgs;
    t->level = 0;
    t->natfn = NULL; /* a trampoline is always unbound before dispatch */
    t->srcText = NULL;
    t->srcStart = 0;
    t->srcEnd = 0;
    return t;
}

/* Function.prototype.toString's exact law as a string value —
 * shared with the spec's ToString(a-function) paths (m_value_string).
 * Assumes f is a function value (callers check) */
MString* m_fn_source(MFn* f) {
    if (f->srcText)
        return m_string_new(f->srcText + f->srcStart,
                            f->srcEnd - f->srcStart);
    char buf[160];
    if (f->boundTarget || !f->name[0])
        return m_string_new("function () { [native code] }",
                            (uint32_t)strlen("function () { [native code] }"));
    snprintf(buf, sizeof buf, "function %s() { [native code] }", f->name);
    return m_string_new(buf, (uint32_t)strlen(buf));
}

/* Function.prototype.toString: the spec law.
 *
 * JS functions (closures — spans captured at OP_CLOSURE mint):
 * the exact source slice, comments and all (node byte-parity).
 * bound trampolines: `function () { [native code] }` (node law).
 * residents & synthetic natives: `function <name>() { [native code] }`,
 * or the anonymous form when the registry entry carries no name.
 * non-fn receivers: the node TypeError (reached via bind). */
MValue native_fn_toString(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_fn(thisv))
        m_throw_named(vm, "TypeError",
                      "Function.prototype.toString requires that 'this' be a Function");
    return m_ptr_value(m_fn_source(m_as_fn(thisv)));
}

/* Function.prototype.bind — collapse nested binds at creation: the bound
 * this of the last .bind() wins, bound args accumulate outer-to-inner */
MValue m_fn_bind(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_fn(thisv))
        m_throw_named(vm, "TypeError",
                      "Function.prototype.bind called on a non-function");
    MFn* src = m_as_fn(thisv);
    MFn* finalTarget = src->boundTarget ? src->boundTarget : src;
    MValue boundThis = argc >= 1 ? args[0]
        : (src->boundTarget ? src->boundThis : M_UNDEFINED);
    uint32_t newN = argc > 1 ? argc - 1 : 0;
    MArray* prev = m_is_arr(src->boundArgs) ? m_as_arr(src->boundArgs) : NULL;
    uint32_t total = (uint32_t)(prev ? prev->len : 0) + newN;
    MValue boundArgs = M_UNDEFINED;
    if (total) {
        MArray* a = m_array_new();
        if (prev)
            for (uint32_t i = 0; i < prev->len; i++)
                m_array_set(a, a->len, prev->items[i]);
        for (uint32_t i = 0; i < newN; i++)
            m_array_set(a, a->len, args[i + 1]);
        boundArgs = m_arr_value(a);
    } else if (prev) {
        boundArgs = src->boundArgs;
    }
    /* spec bind 12: targetName = Get(Target, "name") — Target is the
     * direct receiver of bind (the chained trampoline's own name feeds
     * bind's "bound " prefix: "bound bound target"); the ordinary
     * [[Get]] runs it (an own accessor/data entry shadows the intrinsic
     * synthesis); its throw propagates. spec 13/14: a non-String name
     * becomes the empty string — never a ToString of it */
    MValue tgtNameV = m_vm_get_prop(vm, thisv, "name");
    MValue boundNameV = m_is_string(tgtNameV)
        ? tgtNameV
        : m_ptr_value(m_key_ascii(""));
    /* the promise-internal boxes are CreateBuiltinFunction products —
     * name "" verbatim, no "bound " prefix (spec NewPromiseCapability /
     * the Promise.all resolve-element functions) */
    int verbatimBox = 0;
    if ((finalTarget->idx & MFN_NATIVE) && !finalTarget->boundTarget) {
        uint32_t sb = finalTarget->idx & ~MFN_NATIVE;
        uint32_t pbase = m_registry_offset(MREG_PROMISE_INTERNAL, 0);
        uint32_t pcnt = 0;
        m_registry_table(MREG_PROMISE_INTERNAL, &pcnt);
        if (sb >= pbase && sb < pbase + pcnt) {
            verbatimBox = 1;
            boundNameV = m_ptr_value(m_string_ascii(""));
        }
    }
    return m_fn_value(bound_fn_mint(vm, finalTarget, boundThis, boundArgs,
                                    boundNameV, verbatimBox));
}

/* the resident face-law plants attach FnProp records to every
 * minted resident; internal headroom, not a semantics boundary */
static FnProp sFnProps[1024];
static uint32_t sFnPropCount;

/* — plain-function .prototype (spec: every non-arrow function carries a
 * writable, non-enumerable `prototype`; each closure instance gets its
 * own, created lazily on first read with `constructor: f`). Side table
 * by MFn identity — closures of one def are distinct values, and the
 * default object is stable across reads — boot-lifetime storage. */
/* the PlainProto typedef moved to vm-internal.h (vm-async.c's mint
 * path reaches the lookup) — the table stays here */
PlainProto sPlainProtos[4096];
uint32_t sPlainProtoCount;

PlainProto* plain_proto_find(MFn* f) {
    for (uint32_t i = 0; i < sPlainProtoCount; i++)
        if (sPlainProtos[i].fn == f) return &sPlainProtos[i];
    return NULL;
}

/* — the VM root set (declared here: after the side-table statics) — */

static void roots_program_tree(Program* p) {
    if (!p) return;
    /* constant pools hold the bytecode's referenced strings/values; each
     * FnDef owns a nested Program unit — the whole compile tree walks */
    for (uint32_t k = 0; k < p->poolCount; k++) gc_mark_v(p->pool[k]);
    for (uint32_t d = 0; d < p->tmplSiteCount; d++) {
        const TmplSite* st = &p->tmplSites[d];
        for (uint32_t j = 0; j < st->count; j++) {
            gc_mark_v(st->cooked[j]);
            gc_mark_v(st->raw[j]);
        }
        gc_mark_v(st->cache);
    }
    for (uint32_t d = 0; d < p->functionsCount; d++)
        roots_program_tree(p->functions[d].code);
}

/* the for-of iterator-record hidden keys (defined at the mint site in
 * m_for_of_record); rooted in roots_vm below */
static MValue m_for_of_record_keys[2];
static int m_for_of_record_keys_ready;

static void roots_vm(void) {
    VM* vm = sGcVm;
    if (!vm) return;
    /* the value stack: temps mid-expression are exact roots here — the
     * collector never runs mid-instruction, but the stack is marked in
     * full so the invariant holds anyway */
    for (uint32_t i = 0; i < vm->sp; i++) gc_mark_v(vm->stack[i]);
    gc_mark_v(vm->thisVal);
    gc_mark_v(vm->refBase);
    gc_mark_v(vm->refKey);
    if (vm->currentReaction) gc_mark_any(vm->currentReaction);
    if (vm->topAwaitRoot) gc_mark_any(vm->topAwaitRoot); /*   s2 */
    gc_mark_v(vm->importMeta);
    for (uint32_t i = 0; i < vm->fcount; i++) {
        Frame* f = &vm->frames[i];
        gc_mark_v(f->retThis);
        gc_mark_v(f->asyncPromise);
        gc_mark_v(f->genNode);
        if (f->retFn) m_gc_mark_fn_payload(f->retFn);
        if (f->thisCell) gc_mark_any(f->thisCell);
    }
    if (vm->genProto) gc_mark_any(vm->genProto); /*  the shared face proto */
    if (vm->agenProto) gc_mark_any(vm->agenProto); /*  the async flavor */
    if (vm->genFnProto) gc_mark_any(vm->genFnProto); /*  the family strata */
    if (vm->asyncFnProto) gc_mark_any(vm->asyncFnProto);
    if (vm->asyncGenFnProto) gc_mark_any(vm->asyncGenFnProto);
    for (MUpvalue* u = vm->openUpvalues; u; u = u->next) gc_mark_any(u);
    /* the name-cache keys: rooted so a cached pool string can never be
     * freed and its address reused under a different string */
    for (int i = 0; i < NAME_CACHE; i++)
        if (sNameKey[i]) gc_mark_v(sNameKey[i]);
    for (uint32_t i = 0; i < vm->nGlobals; i++) gc_mark_v(vm->globals[i]);
    /* the boot intrinsic family singletons — GC slab nodes held in
     * static C variables; no enumerator rooted them, so the first
     * collection whose slab pass found their pages fully dead would
     * sweep them and leave the statics dangling over reused memory
     * (the "Iterator next is not a function" and the silent SIGSEGV
     * faces). Every boot static of this class must be rooted. */
    for (int i = 0; i < 4; i++)
        if (sIterProtos[i]) gc_mark_any(sIterProtos[i]);
    /* the for-of iterator-record hidden keys — heap strings minted at
     * first mint, cached in a static; no enumerator rooted them, so the
     * first collection after their creation swept them and every later
     * record unwrap hashed freed slab bytes (the "Map iterator next
     * called on a non-object" face — ASan: heap-use-after-free in
     * m_string_hash, object.c:64). Every boot static of this class
     * must be rooted. */
    if (m_for_of_record_keys_ready) {
        gc_mark_v(m_for_of_record_keys[0]);
        gc_mark_v(m_for_of_record_keys[1]);
    }
    if (sIteratorBaseProto) gc_mark_any(sIteratorBaseProto);
    if (sAsyncIteratorBaseProto) gc_mark_any(sAsyncIteratorBaseProto);
    if (sIteratorHelperProto) gc_mark_any(sIteratorHelperProto);
    if (sWrapForValidIterProto) gc_mark_any(sWrapForValidIterProto);
    if (sRegExpIterProto) gc_mark_any(sRegExpIterProto);
    if (sTaSharedProto) gc_mark_any(sTaSharedProto);
    if (sObjectProtoObj) gc_mark_any(sObjectProtoObj);
    if (vm->root) roots_program_tree(vm->root);
    /* class side-tables: bounded, but their objects must not die while
     * the records exist (FnProp proto/props, extends values; plain-fn
     * prototype caches) */
    for (uint32_t i = 0; i < sFnPropCount; i++) {
        FnProp* p = &sFnProps[i];
        if (p->fn) m_gc_mark_fn_payload(p->fn);
        if (p->proto) gc_mark_any(p->proto);
        if (p->props) gc_mark_any(p->props);
        gc_mark_v(p->fnProto);
        gc_mark_v(p->superClass);
        gc_mark_v(p->dynParent);
        for (uint32_t j = 0; j < p->privCount; j++)
            gc_mark_v(p->privClosures[j]);
    }
    for (uint32_t i = 0; i < sPlainProtoCount; i++) {
        PlainProto* pp = &sPlainProtos[i];
        if (pp->fn) m_gc_mark_fn_payload(pp->fn);
        gc_mark_v(pp->value);
        gc_mark_v(pp->defObj);
    }
}

/* trace_gen: defined in vm-async.c, declared in vm-internal.h */

void vm_gc_boot(void) {
    gc_set_tracer(GC_FN, trace_fn);
    gc_set_tracer(GC_UPVALUE, trace_upvalue);
    gc_set_tracer(GC_THISCELL, trace_thiscell);
    gc_set_tracer(GC_GEN, trace_gen); /*  the generator nodes */
    gc_add_roots(roots_vm);
}

/* the current .prototype value: an explicit write wins, else the lazy
 * default (create-once). Arrays/objects chain; null means "no proto". */
/* spec: a primitive's `.constructor` is its boxing ctor — the global
 * function (String/Number/Boolean). Array stays a namespace-object in
 * the model (a documented divergence), so array receivers answer
 * undefined there today. */
MValue prim_constructor(VM* vm, const char* ctorName) {
    int gi = host_global_index(ctorName);
    return gi >= 0 && m_is_fn(vm->globals[gi]) ? vm->globals[gi]
                                               : M_UNDEFINED;
}


/* — the private-element tier (deviations §32) —
 * hidden keys are 0x01/0x02/0x03 + ascii(runtime brand id); the byte
 * is the slot kind (1 = field, 2 = method, 3 = accessor) so a
 * PutValue onto a method reference can throw per spec
 * (PrivateSet [[Kind]] = method -> TypeError) instead of silently
 * storing. The runtime brand id is minted fresh per class evaluation
 * (OP_MINT_BRAND); the declaration-site id emitted in the bytecode is
 * a program-global ordinal used only to resolve through the running
 * closure's brand chain (brand_rt) — two evaluations of one class
 * expression own disjoint runtime ids, so their instances carry
 * disjoint brands, spec-true. */
#define PRIV_KIND_FIELD 1u
#define PRIV_KIND_METHOD 2u
#define PRIV_KIND_ACCESSOR 3u
/* resolve a declaration-site id to this evaluation's runtime brand id.
 * The nearest enclosing scope is the frame's pending brand node (the
 * class evaluation currently open in this frame — e.g. the inline
 * private-field initializer OP_INIT_PRIV_FIELD, which runs in the
 * eval frame itself, not in a member closure); outside an open eval,
 * the running closure's chain (member closures carry their evaluation's
 * node; nested/outer evaluations chain by parent). Unresolvable means
 * the op escaped its declaring class scope — an engine bug, loud by
 * law. */
static uint32_t brand_rt(VM* vm, uint32_t declPid) {
    BrandNode* n = vm->fcount > 0 ? vm->frames[vm->fcount - 1].pendingBrand
                                  : NULL;
    if (!n) n = vm->fn ? vm->fn->brands : NULL;
    for (; n; n = n->parent) {
        for (uint32_t i = 0; i < n->count; i++)
            if (n->declPids[2 * i] == declPid) return n->declPids[2 * i + 1];
    }
    m_fatal("private brand resolution failed (engine bug: a private op "
            "escaped its declaring class scope)");
    return 0; /* unreachable */
}
static MString* priv_key(uint32_t id) {
    char buf[12];
    snprintf(buf, sizeof buf, "\x01%u", id);
    return m_string_new(buf, (uint32_t)strlen(buf));
}
static MString* priv_key_kind(uint32_t kind, uint32_t id) {
    char buf[12];
    int n = snprintf(buf + 1, sizeof buf - 1, "%u", id);
    buf[0] = (char)('\x01' + kind - 1);
    return m_string_new(buf, (uint32_t)n + 1);
}
/* own hidden slot on an object-ish receiver: plain MObject props;
 * functions ride the fnprops side table */
static MObject* priv_props_own(VM* vm, MValue objV, int create) {
    if (m_is_obj(objV)) return m_as_obj(objV);
    if (m_is_fn(objV)) {
        MFn* f = m_as_fn(objV);
        FnProp* p = create ? m_fnprops_attach(vm, f) : fnprops_find(f);
        if (!p) return NULL;
        if (!p->props) {
            if (!create) return NULL;
            p->props = m_object_new();
        }
        return p->props;
    }
    return NULL;
}
/* own-slot presence probe (field, method, accessor — any kind) */
static int priv_has_own(VM* vm, MValue objV, uint32_t id) {
    uint32_t rid = brand_rt(vm, id);
    MObject* props = priv_props_own(vm, objV, 0);
    if (!props) return 0;
    for (uint32_t k = 1; k <= 3; k++) {
        MValue kv = m_ptr_value(priv_key_kind(k, rid));
        if (m_object_find(props, kv) != NULL ||
            m_object_find_accessor(props, kv) != NULL)
            return 1;
    }
    return 0;
}

MValue plain_proto_value(VM* vm, MFn* f) {
    if (f->boundTarget) {
        /* spec: a bound function carries no .prototype; read yields
         * undefined unless one was explicitly assigned */
        PlainProto* bp = plain_proto_find(f);
        return bp ? bp->value : M_UNDEFINED;
    }
    PlainProto* pp = plain_proto_find(f);
    if (!pp) {
        MObject* o = m_object_new();
        /* spec/node: a function's (baseless) .prototype object chains
         * to %Object.prototype% (a generator's overwrites this below
         * with the gen/agen face proto) */
        o->proto = m_object_proto_object();
        /* spec 27.6.4.3 / 27.8.x: a generator function's per-function
         * .prototype carries no own constructor — instances inherit it
         * through the shared %GeneratorPrototype% (which owns
         * constructor → the family prototype object); ordinary
         * functions and class ctors carry it own, non-enumerable */
        FnDef* genDef = NULL;
        if (!(f->idx & MFN_NATIVE) && vm->root &&
            f->idx < vm->root->functionsCount)
            genDef = &vm->root->functions[f->idx];
        if (!genDef || !genDef->isGenerator) {
            m_object_set(o, m_ptr_value(m_key_ascii("constructor")),
                         m_fn_value(f));
            m_object_set_attrs(o, m_ptr_value(m_key_ascii("constructor")),
                               MP_WRITABLE | MP_CONFIGURABLE);
        }
        /* node (and spec): a generator function's .prototype chains to
         * %GeneratorPrototype% — the per-fn proto inherits
         * next/return/throw/@@iterator and the own @@toStringTag, so
         * deleting a shadowing tag reverts to "[object Generator]".
         * The async flavor chains to the async one */
        if (!(f->idx & MFN_NATIVE) && vm->root &&
            f->idx < vm->root->functionsCount) {
            FnDef* def = &vm->root->functions[f->idx];
            if (def->isGenerator)
                o->proto = def->isAsync ? vm->agenProto : vm->genProto;
        }
        if (sPlainProtoCount >= 4096)
            m_fatal("too many function prototypes (profile bound)");
        sPlainProtos[sPlainProtoCount] =
            (PlainProto){f, M_UNDEFINED, m_obj_value(o), 0};
        pp = &sPlainProtos[sPlainProtoCount++];
        pp->defObj = m_obj_value(o);
    }
    return pp->value != M_UNDEFINED ? pp->value : pp->defObj;
}

/* the [[Prototype]] link for a freshly constructed instance — one law
 * for every ctor path: an MObject value links directly; a fn-typed
 * value (`F.prototype = someFn`) plants a marked own __proto__ slot
 * (MP_PROTO_SLOT — the flat model can't point MObject->proto at an
 * MFn), with the MObject link falling back to %Object.prototype% so
 * the chain walk never dead-ends; anything else (null/undefined/
 * primitives) chains to %Object.prototype% (spec
 * OrdinaryCreateFromConstructor; node-probed) */
MObject* kind_proto_obj(VM* vm, const char* globalName); /* fwd */
void mint_proto_link(VM* vm, MObject* fresh, MValue protoVal) {
    if (m_is_obj(protoVal)) {
        fresh->proto = m_as_obj(protoVal);
        return;
    }
    if (m_is_arr(protoVal)) {
        /* an array-typed [[Prototype]] (`function F() {}; F.prototype =
         * new Array(1, 2, 3); new F()`) — the flat model can't point an
         * MObject at an MArray, so the link rides the same own marked
         * __proto__ slot fn-typed links ride, and the read/set walks
         * dispatch on m_is_arr before any m_as_obj type-pun. The
         * never-dead-ended backstop is the Array kind face (the closest
         * MObject — %Array.prototype%); walks that don't understand the
         * slot still resolve constructor/forEach for the instance */
        m_object_set_proto_slot(fresh,
                                m_ptr_value(m_key_ascii("__proto__")),
                                protoVal);
        MObject* kp = kind_proto_obj(vm, "Array");
        if (kp) fresh->proto = kp;
        else fresh->proto = m_object_proto_object();
        return;
    }
    if (m_is_fn(protoVal)) {
        m_object_set_proto_slot(fresh,
                                m_ptr_value(m_key_ascii("__proto__")),
                                protoVal);
        fresh->proto = m_object_proto_object();
        return;
    }
    fresh->proto = m_object_proto_object();
}

/* function integrity: functions are ordinary objects, so
 * seal/freeze police their own props. The level lives in the MFn itself
 * — a side table keyed by pointer would outlive a collected function and
 * alias a fresh one at the same address. Deliberately not a FnProp: a
 * class-props record would shadow the plain-prototype registry. */
uint8_t m_fn_integrity(MFn* f) { return f ? f->level : 0; }

void m_fn_set_integrity(MFn* f, uint8_t level) {
    if (f && f->level < level) f->level = level;
}

/* with every resident minted at boot, the props table can reach
 * 1024 entries — the linear scan sat on hot member-read paths (every
 * `f.constructor`, every fn-props accessor read). An open-addressing
 * index on the MFn pointer makes find O(1); the linear array stays the
 * storage (attach order == spec key order is not needed anywhere). */
#define FN_PROP_IDX_SIZE 2048
static int32_t sFnPropIndex[FN_PROP_IDX_SIZE];
static int sFnPropIndexInit = -1;
static uint32_t fn_prop_hash(const void* p) {
    uint64_t h = (uint64_t)(uintptr_t)p * 0x9E3779B97F4A7C15ull;
    h ^= h >> 29;
    return (uint32_t)(h & (FN_PROP_IDX_SIZE - 1));
}
FnProp* fnprops_find(MFn* f) {
    if (sFnPropIndexInit < 0) return NULL;
    uint32_t i = fn_prop_hash(f);
    for (;;) {
        int32_t slot = sFnPropIndex[i];
        if (slot < 0) return NULL;
        if (sFnProps[slot].fn == f) return &sFnProps[slot];
        i = (i + 1) & (FN_PROP_IDX_SIZE - 1);
    }
}

/* The one [[GetPrototypeOf]] implementation: every face that
 * needs a spec [[Prototype]] answer — Object.getPrototypeOf, the
 * instanceof/isPrototypeOf walks, the for-in enumeration walk — shares
 * this. Function hops resolve: explicit fnProto link (class extends,
 * the %TypedArray% intrinsic tier) → the closure-kind family faces for
 * JS closures (generator/async/asyncgen) → %Function.prototype%. The
 * family ctors chain to the internal %Function% intrinsic via their
 * explicit fnProto (which is itself not exposed as a global). */
MValue m_next_proto_value(VM* vm, MValue v) {
    if (m_is_obj(v)) {
        /* an own __proto__ slot marked MP_PROTO_SLOT is this model's
         * representation of a function-typed [[Prototype]] (see
         * OP_SET_OBJ_PROTO): it is what getPrototypeOf must report for
         * the {__proto__: fn} shape — and for the stratum's family
         * prototype objects. An ordinary data property of the same
         * name never counts. */
        MObject* o = m_as_obj(v);
        MValue* own = m_object_find(o, m_ptr_value(m_key_ascii("__proto__")));
        if (own) {
            int isAcc = 0;
            uint8_t at = m_object_own_attrs(o, m_ptr_value(m_key_ascii("__proto__")), &isAcc);
            if (!isAcc && (at & MP_PROTO_SLOT))
                return *own; /*  any retarget incl. fn/arr/exotic/M_NULL */
        }
        return o->proto ? m_obj_value(o->proto) : M_NULL;
    }
    if (m_is_fn(v)) {
        MFn* f = m_as_fn(v);
        FnProp* p = fnprops_find(f);
        /* the runtime [[Prototype]] retarget (Object.
         * setPrototypeOf on a function stores it here) wins over the
         * mint-time fnProto link — the spec's GetPrototypeOf is one
         * truth for every consumer (getPrototypeOf, instanceof,
         * for-in, super base resolution) */
        if (p && p->dynParent != M_UNDEFINED) return p->dynParent;
        MValue fp = p ? p->fnProto : M_UNDEFINED;
        if (fp != M_UNDEFINED) return fp;
        if (!(f->idx & MFN_NATIVE) && vm->root &&
            f->idx < vm->root->functionsCount) {
            const FnDef* def = &vm->root->functions[f->idx];
            if (def->isGenerator)
                return m_obj_value(def->isAsync ? vm->asyncGenFnProto
                                                 : vm->genFnProto);
            if (def->isAsync) return m_obj_value(vm->asyncFnProto);
        }
        /* every other function face — user fns, arrows, methods, bound
         * trampolines, resident natives — chains to %Function.prototype% */
        return vm->fnStratumFP ? m_fn_value(vm->fnStratumFP) : M_NULL;
    }
    /* containers/arrays open on the kind prototype (the flat-carrier
     * law — Object.prototype closes every kind chain) */
    if (m_is_arr(v) || m_is_set(v) || m_is_map(v) || m_is_promise(v) ||
        m_is_arraybuffer(v) || m_is_dataview(v) || m_is_typedarray(v)) {
        /* the Set/Map runtime wire holds any Object or
         * M_NULL — it shadows the override when set */
        if (m_is_set(v) && m_as_set(v)->protoV != M_UNDEFINED)
            return m_as_set(v)->protoV;
        if (m_is_map(v) && m_as_map(v)->protoV != M_UNDEFINED)
            return m_as_map(v)->protoV;
        /* an own __proto__ slot marked MP_PROTO_SLOT in the
         * carrier named store is this model's representation of a
         * per-instance runtime retarget (Object.setPrototypeOf) — it
         * holds any value (M_NULL included) and wins over the mint-time
         * override and the kind-proto chain */
        MObject* carrier = NULL;
        if (m_is_arr(v)) carrier = m_as_arr(v)->named;
        else if (m_is_promise(v)) carrier = m_as_promise(v)->named;
        else if (m_is_typedarray(v)) carrier = m_as_typedarray(v)->named;
        else if (m_is_arraybuffer(v)) carrier = m_as_arraybuffer(v)->named;
        else if (m_is_dataview(v)) carrier = m_as_dataview(v)->named;
        if (carrier) {
            MValue wk = m_ptr_value(m_string_ascii("__proto__"));
            int isAccW = 0;
            MAccessor* wacc = m_object_find_accessor(carrier, wk);
            if (wacc) { /* an accessor named __proto__ in the store —
                ordinary own accessor, not the wire — falls through */ }
            else {
                MValue* wslot = m_object_find(carrier, wk);
                if (wslot) {
                    uint8_t atW = m_object_own_attrs(carrier, wk, &isAccW);
                    if (!isAccW && (atW & MP_PROTO_SLOT))
                        return *wslot;
                }
            }
        }
        /* a per-instance [[Prototype]] override (subclassed
         * natives) wins over the flat kind-proto chain */
        MObject* ov = m_special_proto_override(v);
        if (ov) return m_obj_value(ov);
        MObject* kp = kind_proto_singleton(vm, v);
        return kp ? m_obj_value(kp) : M_NULL;
    }
    return M_NULL;
}


/* the [[HomeObject]] mint kind of a closure's FnDef —
 * 0 = none, 1 = an object literal's member, 2 = an instance member /
 * constructor (home = the methods object), 3 = a static member
 * (home = the class constructor). Hostile-native safe. */
static uint8_t fn_homekind(VM* vm, MFn* f) {
    if (!vm->root || (f->idx & MFN_NATIVE)) return 0;
    if (f->idx >= vm->root->functionsCount) return 0;
    return vm->root->functions[f->idx].homeKind;
}

/* fwd: defined with the JS-closure virtual owns below */
int fn_has_prototype_slot(const FnDef* def, const MFn* f);

/* arity law, factored for the gOPD synthesis: JS closures
 * carry the number of formal parameters before the first defaulted one
 * (spec's ExpectedArgumentCount; a trailing rest parameter never
 * counts); bound trampolines answer max(0, target.length - boundArgs).
 * Returns -1 for "the value reads undefined" (native residents). */
/* spec bind 5–7: targetLen = Get(Target, "length"). The target's own
 * side-table entry (a defineProperty'd length — an accessor's getter is
 * invoked per [[Get]]) shadows the intrinsic synthesis; a non-number is
 * 0; bound targets recurse one level. -1 signals an untracked native. */
double fn_length_value(VM* vm, MFn* f); /* fwd: bound targets recurse one level */
static MValue bound_target_length(VM* vm, MFn* t) {
    MValue klen = m_ptr_value(m_string_ascii("length"));
    FnProp* fp = fnprops_find(t);
    if (fp && fp->props) {
        MAccessor* acc = m_object_find_accessor(fp->props, klen);
        if (acc) {
            if (acc->get == M_UNDEFINED) return M_UNDEFINED;
            return m_call_value(vm, acc->get, m_fn_value(t), NULL, 0);
        }
        MValue* own = m_object_find(fp->props, klen);
        if (own) return *own;
    }
    double d = fn_length_value(vm, t);
    return d < 0 ? M_UNDEFINED : m_number_value(d);
}
double m_fn_length_value(VM* vm, MFn* f) { return fn_length_value(vm, f); }
double fn_length_value(VM* vm, MFn* f) {
    FnDef* d;
    if (f->boundTarget) {
        uint32_t nb = m_is_arr(f->boundArgs)
                          ? m_as_arr(f->boundArgs)->len : 0;
        /* spec bind 6: L = max(0, ToInteger(Get(Target, "length")) − argc);
         * +∞ survives (node: bound.length can be Infinity); −∞ and NaN
         * collapse to 0 the same way ToInteger does */
        MValue tlv = bound_target_length(vm, f->boundTarget);
        if (!m_is_number(tlv)) return 0;
        double tl = m_as_double(tlv);
        if (!isnan(tl)) {
            if (tl > 0) tl = floor(tl);
            else if (tl < 0) tl = ceil(tl);
            else tl = 0; /* -0 */
        } else tl = 0;
        tl -= (double)nb;
        if (isnan(tl)) return 0;
        if (tl == 0) return 0; /* −0 → +0 */
        return tl < 0 ? 0 : tl; /* −∞→0; +∞−nb=+∞ */
    }
    if (f->idx & MFN_NATIVE) {
        /* node's one abstract-but-length-pinned native: the
         * %TypedArray% intrinsic reads .length === 0 */
        if (f->name && strcmp(f->name, "TypedArray") == 0) return 0;
        /* the well-known-symbol self fns (%IteratorPrototype% /
         * %AsyncIteratorPrototype% @@iterator faces) are length 0 */
        if (f->name && (strcmp(f->name, "[Symbol.iterator]") == 0 ||
                        strcmp(f->name, "[Symbol.asyncIterator]") == 0 ||
                        strcmp(f->name, "[Symbol.asyncDispose]") == 0))
            return 0;
        uint32_t base = f->idx & ~MFN_NATIVE;
        int l = base < (uint32_t)kNativeLengthCount ? kNativeLength[base] : -1;
        /* the promise-internal arms have no node twin — the spec
         * creates these as CreateBuiltinFunction closures with
         * length 1; mikro's synthetic arity accounting: NewPromiseCapability's
         * resolve/reject (bound with the capability prepended, one
         * splice) report 2 so the trampoline synthesizes max(0, 2−1) = 1,
         * and the element/finally arms (bound box as `this`, zero
         * splices) report 1 directly (sec-promise-resolve-functions) */
        if (l < 0) {
            if (base == m_registry_offset(MREG_PROMISE_INTERNAL, 1) ||
                base == m_registry_offset(MREG_PROMISE_INTERNAL, 2))
                return 2;
            if (base == m_registry_offset(MREG_PROMISE_INTERNAL, 7) ||
                base == m_registry_offset(MREG_PROMISE_INTERNAL, 8))
                return 1;
        }
        return l; /*  the resident spec-length table; -1 for internal natives */
    }
    if (!vm->root || f->idx >= vm->root->functionsCount) return -1;
    d = &vm->root->functions[f->idx];
    return d->firstDefault != 0xFFFFFFFFu ? (double)d->firstDefault
                                           : (double)d->nparams;
}

/* a JS closure's virtual own descriptors — length/name are
 * {writable:false, enumerable:false, configurable:true} (the spec mint);
 * prototype (when fn_has_prototype_slot) is
 * {writable:true, enumerable:false, configurable:false} over the lazy
 * per-fn prototype object (the class mint's real side-object entry is
 * reported by the ordinary path with its own attrs). Bound trampolines
 * carry length/name only. Natives answer M_UNDEFINED. */
static MValue m_fn_desc_build(MValue value, uint8_t attrs) {
    MObject* d = m_object_new();
    m_object_set(d, m_ptr_value(m_key_ascii("value")), value);
    m_object_set(d, m_ptr_value(m_key_ascii("writable")),
                 (attrs & MP_WRITABLE) ? M_TRUE : M_FALSE);
    m_object_set(d, m_ptr_value(m_key_ascii("enumerable")),
                 (attrs & MP_ENUMERABLE) ? M_TRUE : M_FALSE);
    m_object_set(d, m_ptr_value(m_key_ascii("configurable")),
                 (attrs & MP_CONFIGURABLE) ? M_TRUE : M_FALSE);
    return m_obj_value(d);
}
MValue m_fn_own_descriptor(VM* vm, MValue fnValue, MValue key) {
    if (!m_is_string(key)) return M_UNDEFINED; /* symbols → props table */
    MFn* f = m_as_fn(fnValue);
    MString* ks = m_as_string(key);
    if (m_string_eq_ascii(ks, "length")) {
        double d = fn_length_value(vm, f);
        if (d < 0) return M_UNDEFINED;
        return m_fn_desc_build(m_number_value(d), MP_CONFIGURABLE);
    }
    if (m_string_eq_ascii(ks, "name")) {
        /* residents synthesize from the resident name (the own-plant pass
         * at the end of init_runtime makes this path unreachable for
         * minted residents; kept for completeness) */
        return m_fn_desc_build(
                               m_ptr_value(m_string_new(f->name ? f->name : "",
                                                        f->name ? (uint32_t)strlen(f->name) : 0)),
                               MP_CONFIGURABLE);
    }
    if (m_string_eq_ascii(ks, "prototype")) {
        if (f->boundTarget) return M_UNDEFINED;
        if (f->idx & MFN_NATIVE) return M_UNDEFINED;
        if (!vm->root || f->idx >= vm->root->functionsCount)
            return M_UNDEFINED;
        const FnDef* def = &vm->root->functions[f->idx];
        if (!fn_has_prototype_slot(def, f)) return M_UNDEFINED;
        FnProp* p = fnprops_find(f);
        if (p && p->props && m_object_find(p->props, key))
            return M_UNDEFINED; /* the class mint reports its own entry */
        return m_fn_desc_build(plain_proto_value(vm, f), MP_WRITABLE);
    }
    return M_UNDEFINED;
}

/* JS-closure virtual own keys : length, name always; prototype
 * for constructible non-method non-arrow functions and generators.
 * Natives keep their side-object truth. Bound trampolines: length
 * and name only. */
int fn_has_prototype_slot(const FnDef* def, const MFn* f) {
    return ((!def->isArrow && !def->isMethod && !def->isAsync) ||
            def->isGenerator) &&
           !f->boundTarget;
}

/* JS closures' own-key list: the spec mint order —
 * integer-like statics ascending, then length, name, prototype, then
 * string statics in insertion order — synthesized from the FnDef/FnProp
 * record (never stale). Natives keep their side-object truth and get
 * M_UNDEFINED (their gOPN arm falls through to the plain-object path).
 * Symbols ride getOwnPropertySymbols. */
MValue m_fn_own_property_names(VM* vm, MValue fnValue) {
    MFn* f = m_as_fn(fnValue);
    if ((f->idx & MFN_NATIVE) || f->boundTarget) {
        if (f->boundTarget) {
            /* bound functions: own keys are length, name (no prototype) */
            MArray* r = m_array_new();
            m_array_set(r, r->len, m_ptr_value(m_key_ascii("length")));
            m_array_set(r, r->len, m_ptr_value(m_key_ascii("name")));
            return m_arr_value(r);
        }
        return M_UNDEFINED; /* natives: side-object truth */
    }
    if (!vm->root || f->idx >= vm->root->functionsCount) return M_UNDEFINED;
    FnDef* def = &vm->root->functions[f->idx];
    MArray* r = m_array_new();
    FnProp* p = fnprops_find(f);
    MObject* props = p ? p->props : NULL;
    /* pass 1: integer-like statics, ascending (enum order) */
    if (props) {
        MEnumCursor ec = {0};
        MEnumItem it;
        while (m_enum_next(props, &ec, &it)) {
            if (!m_is_string(it.key)) continue;
            uint32_t ix;
            if (m_key_to_index(it.key, &ix)) m_array_set(r, r->len, it.key);
        }
    }
    int lenTomb = 0, nameTomb = 0;
    if (props) {
        MValue lk = m_ptr_value(m_key_ascii("length"));
        MValue nk = m_ptr_value(m_key_ascii("name"));
        MValue* lrec = m_object_find(props, lk);
        MValue* nrec = m_object_find(props, nk);
        int isAccl = 0, isAccn = 0;
        if (lrec) {
            uint8_t atL = m_object_own_attrs(props, lk, &isAccl);
            if (!isAccl && atL == MP_PROTO_SLOT) lenTomb = 1;
        }
        if (nrec) {
            uint8_t atN = m_object_own_attrs(props, nk, &isAccn);
            if (!isAccn && atN == MP_PROTO_SLOT) nameTomb = 1;
        }
    }
    if (!lenTomb)
        m_array_set(r, r->len, m_ptr_value(m_key_ascii("length")));
    if (!nameTomb)
        m_array_set(r, r->len, m_ptr_value(m_key_ascii("name")));
    int hasProto = fn_has_prototype_slot(def, f);
    if (hasProto)
        m_array_set(r, r->len, m_ptr_value(m_key_ascii("prototype")));
    /* pass 2: string statics in insertion order, deduping the three
     * virtual owns and everything already emitted */
    if (props) {
        MEnumCursor ec = {0};
        MEnumItem it;
        while (m_enum_next(props, &ec, &it)) {
            if (!m_is_string(it.key)) continue;
            MString* ks = m_as_string(it.key);
            if (m_string_eq_ascii(ks, "length") || m_string_eq_ascii(ks, "name") ||
                m_string_eq_ascii(ks, "prototype")) continue;
            uint32_t ix;
            if (m_key_to_index(it.key, &ix)) continue;
            m_array_set(r, r->len, it.key);
        }
    }
    return m_arr_value(r);
}


int m_fn_has_own_key(VM* vm, MValue fnValue, MValue key) {
    MFn* f = m_as_fn(fnValue);
    FnProp* pt = fnprops_find(f);
    if (pt && pt->props) {
        MValue* rec = m_object_find(pt->props, key);
        if (rec) {
            int isAccR;
            uint8_t atR = m_object_own_attrs(pt->props, key, &isAccR);
            if (!isAccR && atR == MP_PROTO_SLOT)
                return 0; /* the intrinsic-delete tombstone */
            return 1; /* a live own record — the props table is the face */
        }
    }
    if (!m_is_string(key)) return 0;
    MString* ks = m_as_string(key);
    if (f->boundTarget) /* bound trampolines (MFN_NATIVE|reg offset): length, name */
        return m_string_eq_ascii(ks, "length") || m_string_eq_ascii(ks, "name");
    if (f->idx & MFN_NATIVE) return 0;
    if (!vm->root || f->idx >= vm->root->functionsCount) return 0;
    const FnDef* def = &vm->root->functions[f->idx];
    if (m_string_eq_ascii(ks, "length") || m_string_eq_ascii(ks, "name"))
        return 1;
    if (m_string_eq_ascii(ks, "prototype"))
        return fn_has_prototype_slot(def, f);
    return 0;
}

FnProp* m_fnprops_attach(VM* vm, MFn* f) {
    (void)vm;
    if (sFnPropIndexInit < 0) {
        memset(sFnPropIndex, 0xFF, sizeof sFnPropIndex);
        sFnPropIndexInit = 0;
    }
    FnProp* existing = fnprops_find(f);
    if (existing) return existing;
    if (sFnPropCount >= 1024) m_fatal("too many classes (profile bound)");
    FnProp* p = &sFnProps[sFnPropCount++];
    {
        uint32_t i = fn_prop_hash(f);
        while (sFnPropIndex[i] >= 0) i = (i + 1) & (FN_PROP_IDX_SIZE - 1);
        sFnPropIndex[i] = (int32_t)(sFnPropCount - 1);
    }
    p->fn = f;
    p->proto = NULL;
    p->props = NULL;
    p->superClass = M_UNDEFINED;
    p->dynParent = M_UNDEFINED;
    p->fnProto = M_UNDEFINED; /* attach: fall back to p->proto (flat law) */
    p->privCount = 0;
    for (uint32_t i = 0; i < 64; i++) {
        p->privClosures[i] = M_UNDEFINED;
        p->privIds[i] = 0;
    }
    return p;
}

static int native_is_new_only(const char* name); /* fwd: defined with
    the call-only list below; the gate is order-critical for plain calls */
static MValue call_native(VM* vm, MFn* f, MValue thisv, uint32_t argc, uint32_t argBase) {
    /* [[Construct]]-only natives refuse plain calls (V8's message) */
    if (!vm->nativeConstruct && f->name && native_is_new_only(f->name))
        m_throw_named(vm, "TypeError",
                      "Constructor %s requires 'new'", f->name);
    /* the fn pointer rides the resident itself (minted once) — this
     * arm was measured second-largest of the invoke path's ~12 ns
     * remainder */
    if (!f->natfn) m_fatal("call_native on a non-resident fn");
    return f->natfn(vm, thisv, &vm->stack[argBase], argc);
}

/* — exceptions —
 *
 * A JS `throw` (or a runtime error converted via m_throw_named) unwinds to
 * the innermost active handler, across any number of C frames (natives,
 * m_call_value boundaries). Mechanism: setjmp/longjmp, with a checkpoint
 * chain on the VM — one node per exec() level. Each exec's landing pad
 * claims the pending throw when the claimed handler lives in a frame it
 * owns; otherwise it longjmps outward. Frame truncation below restores
 * the handler chain LIFO-style, so the ring stays innermost-first.
 *
 * Discipline: nothing in the unwind path relies on C-local state that was
 * set before the longjmp — everything flows through VM members. Abandoning
 * C frames mid-native is safe here because this engine allocates
 * leaked at boot by design and never holds resources needing cleanup. */
/* HANDLERS_MAX / sHandlers / nHandlers: moved to vm-internal.h (the
 * suspension machinery rebuilds the window) — definitions stay here */
MHandler sHandlers[HANDLERS_MAX];
uint32_t nHandlers; /* LIFO stack top */

/* the suspension/generator forwards moved with their definitions to
 * vm-async.c — vm-internal.h provides the rest */
static MValue exec_impl(VM* vm, uint32_t frameFloor);
int native_in_segment_str(MRegId id, MString* key);

static void print_uncaught(VM* vm, MValue v) {
    (void)vm;
    if (m_is_obj(v)) {
        MValue n = m_object_get(m_as_obj(v),
                                m_ptr_value(m_key_ascii("name")));
        MValue msg = m_object_get(m_as_obj(v),
                                  m_ptr_value(m_key_ascii("message")));
        const char* ns = m_is_string(n) ? m_str_utf8dup(m_as_string(n)) : NULL;
        const char* ms = m_is_string(msg) ? m_str_utf8dup(m_as_string(msg)) : NULL;
        if (ns && ms) { fprintf(stderr, "mikro: %s: %s\n", ns, ms); exit(1); }
        if (ns) { fprintf(stderr, "mikro: %s\n", ns); exit(1); }
        /* an unnammed thrown object (test262's Test262Error carries
         * only a message): print what the assertion said instead of
         * the opaque "uncaught object" — the census reads it */
        if (ms) { fprintf(stderr, "mikro: %s\n", ms); exit(1); }
        fprintf(stderr, "mikro: uncaught object\n");
        exit(1);
    }
    if (m_is_string(v)) {
        fprintf(stderr, "mikro: uncaught %s\n",
                m_str_utf8dup(m_as_string(v)));
        exit(1);
    }
    if (m_is_number(v)) {
        fprintf(stderr, "mikro: uncaught %g\n", m_as_double(v));
        exit(1);
    }
    if (v == M_TRUE || v == M_FALSE) {
        fprintf(stderr, "mikro: uncaught %s\n", v == M_TRUE ? "true" : "false");
        exit(1);
    }
    if (v == M_NULL) { fprintf(stderr, "mikro: uncaught null\n"); exit(1); }
    fprintf(stderr, "mikro: uncaught value\n");
    exit(1);
}

MValue m_vm_global_at(VM* vm, int globalIndex) {
    if (globalIndex < 0 || (uint32_t)globalIndex >= vm->nGlobals) return M_UNDEFINED;
    return vm->globals[globalIndex];
}

MValue m_error_value(VM* vm, const char* name, const char* message) {
    MObject* o = m_object_new();
    /* link to the Error prototype table so engine-thrown errors satisfy
     * `x instanceof Error`, like user-thrown ones */
    int gi = host_global_index(name); /* the Error-family ctor */
    if (gi >= 0 && m_is_fn(vm->globals[gi])) {
        FnProp* ep = fnprops_find(m_as_fn(vm->globals[gi]));
        o->proto = ep ? ep->proto : NULL;
    } else { /* not a known error name: fall back to the Error table */
        int errIdx = native_in_segment(MREG_ERROR, "Error");
        if (errIdx >= 0) {
            FnProp* ep = fnprops_find(m_native_fn_at_impl(vm, (uint32_t)errIdx));
            o->proto = ep ? ep->proto : NULL;
        }
    }
    /* message/name are writable, non-enumerable, configurable (spec) —
     * `JSON.stringify(new Error("x"))` is "{}" and Object.keys is []
     * in node; mikro's mint matches (an enumerable flags bug leaked
     * into both). Set, then re-attribute. */
    MValue nameKey = m_ptr_value(m_key_ascii("name"));
    m_object_set(o, nameKey,
                 m_ptr_value(m_string_new(name, (uint32_t)strlen(name))));
    m_object_set_attrs(o, nameKey, MP_WRITABLE | MP_CONFIGURABLE);
    MValue msgKey = m_ptr_value(m_key_ascii("message"));
    m_object_set(o, msgKey,
                 m_ptr_value(m_string_new(message, (uint32_t)strlen(message))));
    m_object_set_attrs(o, msgKey, MP_WRITABLE | MP_CONFIGURABLE);
    o->isErrorObject = 1; /* inspect renders `Name: message`  */
    return m_obj_value(o);
}

/* claim the innermost handler (or uncaught-exit), then land on a checkpoint */
_Noreturn void m_throw(VM* vm, MValue v) {
    vm->asyncReturnPending = 0; /* this throw is not (yet) a promise return */
    vm->nativeConstruct = 0;    /* the guest is unwinding — the flag never leaks */
    int haveHandler = nHandlers > 0;
    MHandler h = {0};
    uint32_t scanFrom = 0;
    if (haveHandler) {
        h = sHandlers[--nHandlers];
        /* the absorb sentinel shares its frame index with the handler frame
         * it guards, so the async scan must include that frame — starting
         * one above it left a throwing async then-handler's own promise
         * unsettled forever. */
        scanFrom = (h.pc == ABSORB_BOUNDARY) ? h.frameIdx : h.frameIdx + 1;
        vm->absorbRequested = (h.pc == ABSORB_BOUNDARY) ? 1 : 0;
    } else {
        vm->absorbRequested = 0;
    }

    /* spec: an exception escaping an async body rejects that frame's
     * promise and the call site receives the promise as a normal value —
     * it must not resume a handler armed outside the async call. Find
     * the innermost async frame above the claimed position; if one
     * exists, unwind to it as a rejected-promise return. The claimed
     * handler (if any) remains armed for the caller's continuation. */
    uint32_t j = UINT32_MAX;
    for (uint32_t i = scanFrom; i < vm->fcount; i++)
        if (vm->frames[i].asyncPromise != M_UNDEFINED) j = i;
    if (j != UINT32_MAX) {
        Frame* fr = &vm->frames[j];
        MValue ap = fr->asyncPromise; /* the innermost async frame's own */
        /* dying frames lose any pending class-evaluation brand scope —
         * their class evals are over (exceptions escape them) */
        for (uint32_t i = j; i < vm->fcount; i++)
            vm->frames[i].pendingBrand = NULL;
        for (uint32_t i = j; i < vm->fcount; i++) {
            MValue p2 = vm->frames[i].asyncPromise;
            if (p2 != M_UNDEFINED) {
                vm->frames[i].asyncPromise = M_UNDEFINED;
                m_promise_settle(vm, m_as_promise(p2), 2, v);
            }
        }
        close_upvalues(vm, fr->localsBase); /* frames [j, fcount) die here */
        vm->unit = fr->retUnit;
        vm->base = fr->retBase;
        vm->fn = fr->retFn;
        vm->thisVal = fr->retThis;
        vm->fcount = j;
        nHandlers = fr->handlerEntry; /* the dying body's handlers die too;
                                         h (outside j) survives the claim */
        if (fr->genNode != M_UNDEFINED) {
            /* the dying async body is an async generator
             * floor — its request promise just rejected (above, via the
             * asyncPromise settle); the node takes the done-state laws:
             * the queue drains (FIFO), the drive flag frees; the parked
             * frames, if any, are dead now (their g->sus must not be
             * resurrected by a stray reaction — done gates the drives) */
            MGenerator* g = (MGenerator*)m_as_ptr(fr->genNode);
            if (g->isAsync) {
                g->done = 1;
                g->state = M_GEN_DONE;
                g->driving = 0;
                g->curReq = M_UNDEFINED;
                ag_drain_done(vm, g);
            }
        }
        gen_spans_mark_done(vm, j); /* the sync generators below the async boundary complete too */
        vm->sp = fr->retSp;
        push(vm, ap);
        vm->absorbRequested = 0; /* this is a return, not an absorb */
        vm->asyncReturnPending = 1; /* the owner exec returns the promise */
        vm->resumeFrame = j;
        vm->resumePc = fr->retPc;
        MCheckpoint* cpAsync = vm->checkpointHead;
        if (!cpAsync) print_uncaught(vm, v); /* defensive: unreachable */
        m_longjmp(cpAsync->jb, 1);
    }
    if (!haveHandler) print_uncaught(vm, v); /* no async frame to convert to */
    if (scanFrom < vm->fcount) {
        for (uint32_t i = scanFrom; i < vm->fcount; i++)
            vm->frames[i].pendingBrand = NULL; /* interrupted class evals die with their frames */
        close_upvalues(vm, vm->frames[scanFrom].localsBase);
    }
    uint32_t k = h.frameIdx;
    /* the handler's own frame resumes at the catch: a class evaluation
     * interrupted there (the exception escaped it) is dead, so drop its
     * pending brand scope — closures minted after the catch must bind
     * the enclosing unit's chain, never the dead evaluation's node */
    vm->frames[k].pendingBrand = NULL;
    if (k + 1 < vm->fcount) {
        /* frame k was suspended by its callee; recover its live state from
         * the frame pushed when that callee was entered */
        Frame* fr = &vm->frames[k + 1];
        vm->unit = fr->retUnit;
        vm->base = fr->retBase;
        vm->fn = fr->retFn;
        vm->thisVal = fr->retThis;
    } /* else k == current frame: vm->* already holds frame k's state */
    gen_spans_mark_done(vm, k + 1); /* the sync generator(s) whose body frames are popped here complete (the abrupt-completion law) */
    vm->fcount = k + 1;
    vm->sp = h.sp;
    push(vm, v); /* the exception rides as the catch handler's input */
    vm->resumeFrame = k + 1;
    vm->resumePc = h.pc;
    MCheckpoint* cp = vm->checkpointHead;
    if (!cp) print_uncaught(vm, v); /* defensive: unreachable at top level */
    m_longjmp(cp->jb, 1);
}

_Noreturn void m_throw_named(VM* vm, const char* name, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    m_throw(vm, m_error_value(vm, name, buf));
}

/* — calls — */

/* argBase: where the callee's first argument sits (== new frame base);
 * retSp: stack index the call result replaces on return. For plain calls
 * that's the callee slot; for method invokes it's `this` under the
 * callee, so [obj, fn, args] collapses to one value. Arrows override the
 * receiver: they always run with the this they captured at creation. */
static MThisCell* current_this_cell(VM* vm) {
    MFn* f = vm->fn;
    if (f && !(f->idx & MFN_NATIVE)) {
        FnDef* def = &vm->root->functions[f->idx];
        if (def->isArrow && f->lexThis) return f->lexThis;
    }
    if (vm->fcount > 0 && vm->frames[vm->fcount - 1].thisCell)
        return vm->frames[vm->fcount - 1].thisCell;
    return NULL;
}

/* ResolveThisValue for the executing frame: through the cell when the
 * frame shares a derived ctor's binding (reads see the current binding —
 * an arrow's captured this register could be stale), the register
 * otherwise. V8's exact TDZ text for the sentinel family. */
static MValue frame_this(VM* vm) {
    MThisCell* c = current_this_cell(vm);
    if (c) {
        if (m_is_uninitialized(c->binding))
            m_throw_named(vm, "ReferenceError",
                          "Must call super constructor in derived class "
                          "before accessing 'this' or returning from "
                          "derived constructor");
        return c->binding;
    }
    if (m_is_uninitialized(vm->thisVal))
        m_throw_named(vm, "ReferenceError",
                      "Must call super constructor in derived class "
                      "before accessing 'this' or returning from "
                      "derived constructor");
    return vm->thisVal;
}

/* the arg-shaping half of a call (factoring): rest folding, arity
 * padding, and the hidden arguments slot. Shared by call_function and
 * the call-time generator ghost so the two paths can never drift.
 * argc passed here is the POST-bind-splice count. */
static void call_prologue(VM* vm, FnDef* def, uint32_t argc,
                          uint32_t argBase) {
    /* capture the raw argument window before the rest staging (and the
     * arity padding/truncation) rewrites the slots — the strict
     * `arguments` snapshot reads the call-time values (spec), so the
     * indices never see the staged rest array or the undefined pads */
    MValue* rawArgs = NULL;
    if (def->hasArgsSlot && def->usesArgs && argc > 0) {
        rawArgs = malloc((size_t)argc * sizeof *rawArgs);
        if (!rawArgs) m_fatal("out of memory");
        memcpy(rawArgs, vm->stack + argBase, argc * sizeof *rawArgs);
    }
    if (def->restSlot != 0xFFFFFFFFu) {
        /* rest parameter: fixed args file into their slots; every
         * remaining argument lands in a fresh array at the rest slot */
        uint32_t fixed = def->nparams;
        uint32_t take = argc < fixed ? argc : fixed;
        uint32_t rn = argc > fixed ? argc - fixed : 0;
        MArray* rest = m_array_new();
        m_array_resize(rest, rn);
        for (uint32_t i = 0; i < rn; i++)
            rest->items[i] = vm->stack[argBase + fixed + i];
        vm->sp = argBase + take;
        for (uint32_t i = take; i < fixed; i++) push(vm, M_UNDEFINED);
        push(vm, m_arr_value(rest));
    } else if (argc < def->nparams) {
        /* arity per spec: extras dropped, missing padded with undefined */
        for (uint32_t i = argc; i < def->nparams; i++) push(vm, M_UNDEFINED);
    } else if (argc > def->nparams) {
        vm->sp -= (argc - def->nparams);
    }

    /* the hidden `arguments` slot (hasArgsSlot): every non-arrow call
     * must physically reserve it or the frame is one slot short and local
     * reads land on stale stack memory. When the body resolved the name
     * (usesArgs) it holds the strict-mode — unmapped — array-like
     * snapshot of the actual arguments: indices then length, no callee
     * (spec); extras are read before their slots are reused. */
    if (def->hasArgsSlot) {
        MValue slotV = M_UNDEFINED;
        if (def->usesArgs) {
            MObject* ao = m_object_new();
            ao->isArgsCube = 1;
            ao->proto = m_object_proto_object(); /* spec: getPrototypeOf(arguments) === %Object.prototype% */
            char ib[12];
            for (uint32_t i = 0; i < argc; i++) {
                int n = snprintf(ib, sizeof ib, "%u", i);
                m_object_set(ao, m_ptr_value(m_string_new(ib, (uint32_t)n)),
                             rawArgs ? rawArgs[i] : vm->stack[argBase + i]);
            }
            m_object_set(ao, m_ptr_value(m_key_ascii("length")),
                         m_number_value((double)argc));
            /* cube length/callee are enumerable:false (spec: the strict
             * arguments object's own duo is never enumerated) — the
             * bits ride the new attribute tier */
            m_object_set_attrs(
                ao, m_ptr_value(m_key_ascii("length")),
                MP_WRITABLE | MP_CONFIGURABLE); /* e:false (spec) */
            /* strict `.callee`: a poisoned accessor pair (both sides
             * throw Node-strict's TypeError) — the strict universe's
             * spec shape, never the silent undefined read; attributes
             * e:false c:false per spec */
            {
                int g = native_in_segment(MREG_ARGUMENTS_GUARD, "calleeGuard");
                if (g >= 0) {
                    MValue guard = m_fn_value(m_native_fn_at_impl(vm, (uint32_t)g));
                    m_object_set_accessor_attrs(ao,
                        m_ptr_value(m_key_ascii("callee")),
                        guard, guard, 0);
                }
            }
            slotV = m_obj_value(ao);
        }
        push(vm, slotV);
    }
    free(rawArgs);
}

/* Call a JS closure: generators mint — the call site receives
 * the face object and the body waits for its first next(). Returns 1
 * when a frame was pushed (the caller enters it), 0 when the value at
 * retSp is the wrapped face. */
static int call_function(VM* vm, MFn* fn, uint32_t argc, uint32_t argBase,
                         uint32_t retPc, uint32_t retSp, MValue thisv,
                         int isConstruct, MFn* newTarget) {
    FnDef* def = &vm->root->functions[fn->idx];
    if (!isConstruct && def->isClassCtor) {
        /* node: plain-calling a class constructor (even through
         * Function.prototype.call/apply or a bound target) throws the
         * same TypeError before any parameter semantics run */
        const char* nm = (fn->name && fn->name[0]) ? fn->name : def->name;
        if (nm && nm[0])
            m_throw_named(vm, "TypeError",
                "Class constructor %s cannot be invoked without 'new'", nm);
        m_throw_named(vm, "TypeError",
            "Class constructors cannot be invoked without 'new'");
    }
    if (def->isGenerator) {
        /* rows: g() never runs the body — but per spec (ES2016) the
         * parameter prologue runs at the call, not at first next().
         * The args copy into the node, the face mints, and a call-time
         * ghost frame executes the prelude (arguments staging, defaults,
         * pattern bindings, TDZ bookkeeping): OP_GEN_PSTART parks the
         * captured parameter window in the node and unwinds here. */
        MArray* args = m_array_new();
        m_array_resize(args, argc);
        for (uint32_t i = 0; i < argc; i++)
            args->items[i] = vm->stack[argBase + i];
        MValue face = m_gen_new(vm, m_fn_value(fn), thisv,
                                m_arr_value(args), def->isAsync);
        MGenerator* node = m_gen_node_of(face);
        uint32_t gargBase = vm->sp;
        for (uint32_t i = 0; i < argc; i++) push(vm, args->items[i]);
        call_prologue(vm, def, argc, gargBase);
        /* the absorb boundary for prelude exceptions — the same shape
         * m_call_absorbing_core arms for its JS callees; a throwing
         * initializer surfaces at the g() call site, catchable */
        if (nHandlers >= HANDLERS_MAX)
            m_fatal("too many nested handlers (profile bound)");
        uint32_t boundaryIdx = vm->fcount;
        sHandlers[nHandlers++] =
            (MHandler){boundaryIdx, gargBase, ABSORB_BOUNDARY};
        if (vm->fcount >= FRAMES_MAX)
            m_fatal("call stack overflow: too deep (profile bound)");
        vm->frames[vm->fcount++] =
            (Frame){0, 0, ABSORB_BOUNDARY, vm->unit, vm->base, vm->fn,
                    vm->thisVal, retSp, nHandlers, M_UNDEFINED, gargBase,
                    NULL, 0, 0, argc, m_ptr_value(node), boundaryIdx, 0, 0,
                    NULL, NULL};
        vm->unit = def->code;
        vm->base = gargBase;
        vm->fn = fn;
        vm->thisVal = thisv;
        MValue gout = exec_impl(vm, boundaryIdx);
        if (vm->absorbTag == 1) {
            /* the initializer threw — the g() call itself throws */
            vm->absorbTag = 0;
            m_throw(vm, gout);
        }
        vm->sp = retSp;
        /* spec: the generator object is created after
         * FunctionDeclarationInstantiation — OrdinaryCreateFromConstructor
         * reads the current g.prototype once the parameter evaluation ran
         * (`function* g(a = (g.prototype = null)) {}` must see it; baked at
         * face mint instead, a default-param write was invisible). Re-read
         * the .prototype here: the per-fn object normally wins, the shared
         * prototype is the fallback when it was nulled/replaced */
        {
            /* spec GetPrototypeFromConstructor: Get(fn, 'prototype') —
             * an explicitly assigned non-object (or undefined) falls
             * back to the realm intrinsic; never-assigned yields the
             * per-fn object; an fn-typed value is an Object per spec
             * and rides the fn-typed link law */
            PlainProto* ppRec = plain_proto_find(fn);
            MValue pp = (ppRec && ppRec->assigned)
                            ? ppRec->value : plain_proto_value(vm, fn);
            if (m_is_obj(pp)) m_as_obj(face)->proto = m_as_obj(pp);
            else if (m_is_fn(pp)) mint_proto_link(vm, m_as_obj(face), pp);
            else
                m_as_obj(face)->proto =
                    def->isAsync ? vm->agenProto : vm->genProto;
        }
        push(vm, face);
        return 0; /* the caller flows on at the same pc                 */
    }
    if (def->isArrow) {
        if (fn->lexThis) {
            /* an arrow inside a derived ctor: `this` resolved through the
             * shared cell — the binding may have advanced past the
             * creation-time capture (an early arrow ran super()) */
            thisv = fn->lexThis->binding;
        } else {
            thisv = fn->thisv;
        }
    }

    if (vm->fcount >= FRAMES_MAX) m_fatal("call stack overflow: too deep (profile bound)");
    if (argBase + def->nparams + 32 >= STACK_MAX)
        m_fatal("stack overflow: frame too deep");

    call_prologue(vm, def, argc, argBase);

    MValue asyncPromise = M_UNDEFINED;
    if (def->isAsync) {
        MPromise* ap = m_promise_new();
        asyncPromise = m_promise_value(ap);
    }
    /* derived-ctor construct frames own the invocation's this-binding
     * home: the sentinel = TDZ until super binds it; every lexical arrow
     * created inside will capture this cell (spec env-record sharing) */
    MThisCell* thisCell = NULL;
    if (isConstruct && def->isDerivedCtor) {
        thisCell = gc_alloc(GC_THISCELL, sizeof(MThisCell));
        thisCell->binding = M_UNINITIALIZED;
        thisCell->host = m_fn_value(fn);
    }
    vm->frames[vm->fcount++] =
        (Frame){isConstruct, 0, retPc, vm->unit, vm->base, vm->fn, vm->thisVal,
                retSp, nHandlers, asyncPromise, argBase, thisCell, 0, 0,
                argc, M_UNDEFINED, 0, 0, 0, newTarget, NULL};
    if (vm->fcount > 1) {
        /* a frame born inside a generator's window inherits the
         * drive's markers (finally wrappers yield from above the floor;
         * every nested call carries the node until it returns) */
        Frame* callerF = &vm->frames[vm->fcount - 2];
        Frame* calleeF = &vm->frames[vm->fcount - 1];
        if (callerF->genNode != M_UNDEFINED) {
            calleeF->genNode = callerF->genNode;
            calleeF->genFloor = callerF->genFloor;
        }
    }
    vm->unit = def->code;
    vm->base = argBase; /* arguments are the callee's first local slots */
    vm->fn = fn;
    vm->thisVal = thisv;
    return 1;
}

/* spec [[Construct]]-only natives — a plain call never provides a
 * NewTarget, so these throw TypeError (V8's "Constructor X requires
 * 'new'" is the oracle). One list, consulted by call_native; the
 * construct paths (OP_NEW, super(), the absorb boundaries) set
 * vm->nativeConstruct around the call and sail past the gate */
static int native_is_new_only(const char* name) {
    static const char* const kNewOnly[] = {
        "Int8Array", "Uint8Array", "Uint8ClampedArray",
        "Int16Array", "Uint16Array", "Int32Array", "Uint32Array",
        "Float32Array", "Float64Array", "ArrayBuffer",
        "Map", "Set", "WeakMap", "WeakSet", "Promise", NULL};
    for (int i = 0; kNewOnly[i]; i++)
        if (strcmp(name, kNewOnly[i]) == 0) return 1;
    return 0;
}

/* spec [[Construct]]-absent natives — the call-only global fns
 * (V8: "isNaN is not a constructor"). One list, consulted by the
 * OP_NEW path and the super-call path alike */
int native_is_call_only(const char* name) {
    static const char* const kCallOnly[] = {
        "parseInt", "parseFloat", "isNaN", "isFinite", "decodeURI",
        "decodeURIComponent", "encodeURI", "encodeURIComponent",
        "Symbol", "escape", "unescape", "Function", NULL};
    for (int i = 0; kCallOnly[i]; i++)
        if (strcmp(name, kCallOnly[i]) == 0) return 1;
    return 0;
}

/* super(...) — construct the active constructor's super class with
 * new.target = the active constructor (OrdinaryCreateFromConstructor with
 * NewTarget), bind `this` to the result, and yield undefined.
 * argsStart is where the callee's first argument sits.
 * Returns the pc the dispatch loop should continue at: `pc` unchanged for
 * the direct native path, (uint32_t)-1 when a nested JS frame was pushed. */
/* The current frame's shared this-binding home, if any: derived-ctor
 * construct frames carry it on the frame; arrows nested inside such a
 * ctor carry the same cell on the closure (captured at creation — the
 * spec's lexically captured environment). Everything else has none and
 * `this` stays the plain register. */
/* publish a new this binding: the shared cell (the derived ctor's env
 * record — every lexical arrow sees it) + the register shadow */
static void bind_this_cell(VM* vm, MValue v) {
    MThisCell* c = current_this_cell(vm);
    if (c) c->binding = v;
    vm->thisVal = v;
}

static uint32_t do_super_call(VM* vm, uint32_t argc, uint32_t pc) {
    uint32_t argsStart = vm->sp - argc;
    MFn* active = vm->fn;
    /* lexical arrows resolve their enclosing derived ctor through the
     * shared this-cell (the spec's captured function environment); a
     * direct ctor frame carries the cell on the frame */
    MThisCell* cell = NULL;
    MFn* host = NULL;
    if (active && !(active->idx & MFN_NATIVE)) {
        FnDef* adef = &vm->root->functions[active->idx];
        if (adef->isArrow && active->lexThis) {
            cell = active->lexThis;
            host = m_is_fn(cell->host) ? m_as_fn(cell->host) : NULL;
        }
    }
    if (!cell && vm->fcount > 0 && vm->frames[vm->fcount - 1].thisCell) {
        cell = vm->frames[vm->fcount - 1].thisCell;
        host = active;
    }
    FnProp* p = (host && host->idx != MFN_NATIVE) ? fnprops_find(host)
                                                  : NULL;
    if (!p || p->superClass == M_UNDEFINED)
        m_throw_named(vm, "ReferenceError",
                      "'super()' is only valid in derived class constructors");
    /* spec GetSuperConstructor: the [[GetPrototypeOf]] of the active
     * function, at call time — Object.setPrototypeOf on the class
     * reparents live (S11.8.7 super/call-proto-not-ctor family) */
    MValue parent = p->dynParent;
    if (parent == M_UNDEFINED) parent = p->superClass;
    if (parent == M_NULL)
        /* spec GetSuperConstructor: null superConstructor → TypeError */
        m_throw_named(vm, "TypeError",
                      "Super constructor may not be invoked in a class "
                      "with a null heritage");
    const char* hostName = host && host->name ? host->name : "<anonymous>";
    (void)active;
    if (!m_is_fn(parent))
        m_throw_named(vm, "TypeError",
                      "Super constructor %s of %s is not a constructor",
                      m_str_utf8dup(m_value_string(parent)),
                      hostName);
    MFn* superFn = m_as_fn(parent); /* OP_MAKE_CLASS_EXT validated */
    if (is_native_call(superFn)) {
        const char* sn = superFn->name ? superFn->name : "";
        if (native_is_call_only(sn))
            m_throw_named(vm, "TypeError",
                          "Super constructor %s of %s is not a constructor",
                          sn, hostName);
    }
    /* spec order (SuperCall steps 7 then 10): the parent constructs first,
     * BindThisValue throws after — a second super() re-runs the parent
     * body before the ReferenceError (t262 counts the run) */
    int alreadyBound = cell ? !m_is_uninitialized(cell->binding)
                            : !m_is_uninitialized(vm->thisVal);

    /* spec [[Construct]] of a bound superclass: the target constructs
     * (a bound trampoline is an exotic [[Construct]]-backed fn), the
     * bound this is ignored, and the bound args prepend —
     * `class C extends f.bind(null, 1)` constructs f with (1, ...) */
    if (superFn->boundTarget) {
        MArray* boundArgs = m_is_arr(superFn->boundArgs)
                                ? m_as_arr(superFn->boundArgs) : NULL;
        uint32_t nBound = boundArgs ? (uint32_t)boundArgs->len : 0;
        if (nBound) {
            if (vm->sp + nBound > STACK_MAX)
                m_fatal("stack overflow (locals + temporaries)");
            memmove(vm->stack + argsStart + nBound, vm->stack + argsStart,
                    argc * sizeof *vm->stack);
            for (uint32_t i = 0; i < nBound; i++)
                vm->stack[argsStart + i] = boundArgs->items[i];
            vm->sp += nBound;
            argc += nBound;
        }
        parent = m_fn_value(superFn->boundTarget);
        superFn = superFn->boundTarget;
    }
    MObject* fresh = m_object_new();
    /* new.target semantics (spec OrdinaryCreateFromConstructor): the
     * instance's prototype is the outermost new-expression's target's
     * .prototype — threaded through the whole derived chain on the
     * frames (OP_NEW seeds it with the callee; super() inherits it).
     * Each link re-parents to the outermost target's methods object,
     * so double-derived instances land on the base class's prototype */
    {
        MFn* nt = vm->frames[vm->fcount - 1].newTarget;
        FnProp* np = nt ? fnprops_find(nt) : NULL;
        MObject* fp = (np && np->proto) ? np->proto : NULL;
        if (fp) fresh->proto = fp;
        else if (nt) mint_proto_link(vm, fresh, plain_proto_value(vm, nt));
        else fresh->proto = (p && p->proto) ? p->proto : NULL;
    }
    if (is_native_call(superFn)) {
        vm->nativeConstruct = 1;
        MValue res = call_native(vm, superFn, m_obj_value(fresh), argc,
                                 argsStart);
        vm->nativeConstruct = 0;
        /* the special-object law: a native parent whose
         * ctor mints a container/date/promise exotic keeps it — the
         * spec binds `this` to that exact object */
        if (!prim_spec_object(res))
            res = m_obj_value(fresh);
        else if (fresh->proto)
            /* the exotic binds new.target.prototype as its
             * [[Prototype]] — move the link from the `fresh` object
             * onto the special so every reader (getPrototypeOf,
             * instanceof, the kind-arm walks) sees it */
            m_special_set_proto(res, fresh->proto);
        if (alreadyBound) /* the parent ran; now the double-bind throws */
            m_throw_named(vm, "ReferenceError",
                          "Super constructor may only be called once");
        if (cell) cell->binding = res;
        vm->sp = argsStart;
        push(vm, res);        /* super() evaluates to the constructed object (node-probed) */
        vm->thisVal = res;     /* [[ThisBinding]] = the parent's result */
        return pc;             /* loop's pc++ moves to the next instruction */
    }
    FnDef* sdef = &vm->root->functions[superFn->idx];
    if (sdef->isArrow)
        m_throw_named(vm, "TypeError", "arrow functions are not constructors");
    if (sdef->isGenerator)
        m_throw_named(vm, "TypeError",
                      "generator functions are not constructors");
    if (!call_function(vm, superFn, argc, argsStart, pc + 1, argsStart,
                       m_obj_value(fresh), 1,
                       vm->frames[vm->fcount - 1].newTarget))
        m_fatal("corrupt bytecode: super constructor wrapped a generator");
    vm->frames[vm->fcount - 1].isSuperCall = 1;
    vm->frames[vm->fcount - 1].superRebind = alreadyBound; /* pop path binds
        + throws (the parent body already ran — spec order) */
    return (uint32_t)-1;       /* switch units; callee starts at pc 0 */
}

/* Runtime-error position echo (MIKRO_ERRPOS=1): which function and
 * bytecode offset a throw comes from — the slice has no stack traces,
 * and the bundle smoke runs need findable walls. */
static void m_errpos_note(const char* where, uint32_t pc, const MFn* fn) {
    if (!getenv("MIKRO_ERRPOS")) return;
    fprintf(stderr, "[errpos] %s fn=%s pc=%u\n", where,
            fn && fn->name ? fn->name : "<module>", pc);
}

/* Expand any number of spread elements at masked positions among the
 * call's stack values: [callee, v0..v(total-1)] — each set mask bit
 * marks an iterable spliced in place (the OP_ARR_SPREAD lens: arrays,
 * strings, Sets, Map entries), spec-shaped for `f(42, ...a, ...b, ...)`.
 * Any number of spread elements at any position. */
static uint32_t expand_spread(VM* vm, uint32_t total, uint32_t mask) {
    if (vm->sp < total + 1) m_fatal("stack underflow in spread call");
    uint32_t cap = total < 16 ? 16 : total;
    MValue* out = malloc(sizeof(MValue) * cap);
    if (!out) m_fatal("out of memory");
    uint32_t n = 0;
    #define SP_PUSH(v) do { \
        if (n >= cap) { \
            cap *= 2; \
            out = realloc(out, sizeof(MValue) * cap); \
            if (!out) m_fatal("out of memory"); \
        } \
        out[n++] = (v); \
    } while (0)
    for (uint32_t i = 0; i < total; i++) {
        MValue sv = vm->stack[vm->sp - total + i];
        /* spread positions are compiler-encoded in the low 31 bits —
         * i >= 32 means 1u << i would wrap and alias bit (i % 32) */
        if (i >= 32 || !(mask & (1u << i))) {
            SP_PUSH(sv);
            continue;
        }
        if (m_is_arr(sv)) {
            MArray* a = m_as_arr(sv);
            for (uint32_t k = 0; k < a->len; k++) SP_PUSH(a->items[k]);
        } else if (m_is_string(sv)) {
            MString* st = m_as_string(sv);
            /* the string iterator yields code points: pairs stay whole */
            for (uint32_t k = 0; k < st->len; k += m_string_iter_step(st, k))
                SP_PUSH(m_ptr_value(m_string_units(
                    st->units + k, m_string_iter_step(st, k))));
        } else if (m_is_set(sv) && !((MSet*)m_as_set(sv))->weak) {
            /* deviation 15's array-index lens: a Set spreads its values */
            MSet* sp2 = (MSet*)m_as_set(sv);
            for (uint32_t k = 0; k < sp2->len; k++) SP_PUSH(sp2->items[k]);
        } else if (m_is_map(sv)) {
            /* …and a Map its [k, v] entries, like Array.from(map) */
            MMap* mp = (MMap*)m_as_map(sv);
            for (uint32_t k = 0; k < mp->len; k++) {
                MArray* pair = m_array_new();
                m_array_resize(pair, 2);
                pair->items[0] = mp->keys[k];
                pair->items[1] = mp->vals[k];
                SP_PUSH(m_arr_value(pair));
            }
        } else if (iter_is_iterable(vm, sv)) {
            /* anything carrying @@iterator drives the
             * protocol. A next()
             * throw mid-collect propagates raw (node's spread of a
             * throwing iterator throws through the call) */
            MArray* collected = m_array_new();
            iter_collect(vm, sv, collected);
            for (uint32_t k = 0; k < collected->len; k++)
                SP_PUSH(collected->items[k]);
        } else {
            free(out);
            m_throw_named(vm, "TypeError", "%s is not iterable",
                          m_str_utf8dup(m_is_obj(sv)
                                            ? m_inspect(vm, sv)
                                            : m_value_string(sv)));
        }
    }
    vm->sp -= total;
    for (uint32_t i = 0; i < n; i++) push(vm, out[i]);
    free(out);
    #undef SP_PUSH
    return n;
}

/* — property protocol — */

int name_is(MString* s, const char* lit) {
    return m_string_eq_ascii(s, lit);
}

/* does this hop own a virtual .prototype slot (spec
 * IsConstructor — arrows/async/methods and bound trampolines do not;
 * every generative face and native ctor face does)? */
int fn_hop_owns_proto_slot(VM* vm, MFn* f) {
    if (f->boundTarget) return 0;
    if (f->idx & MFN_NATIVE) return 1;
    if (!vm->root || f->idx >= vm->root->functionsCount) return 1;
    return fn_has_prototype_slot(&vm->root->functions[f->idx], f);
}

/* the five names a function always owns a synthesized virtual
 * face for — OrdinaryGet checks the receiver's own face first, so a
 * chain-hop own hit on these must never be served (an inherited static
 * named 'prototype'/'name'/'length'/'caller'/'arguments' loses to the
 * fn's own virtual descriptor in spec order; a class ctor's own static
 * named 'name' is served by the p->props arm above the chain walk). */
int name_is_synth_face(MString* s) {
    return name_is(s, "prototype") || name_is(s, "name") ||
           name_is(s, "length") || name_is(s, "caller") ||
           name_is(s, "arguments");
}

/* normalize an indexed key into a boxed property-key string value */
/* the live VM for coerce-time throws from non-VM plumbing (key_to_string:
 * symbol-key loudness). Set once per vm_run; the process is one-shot. */
static VM* sVMForKey;

/* CanonicalNumericIndexString (spec 7.1.21): "-0" → -0; everything else
 * round-trips through Number::toString. The typed-array exotic Get walks
 * off this — a canonical key never sees the prototype chain. */
static int canonical_numeric_string(VM* vm, MString* s, double* out) {
    if (s->len == 0) return 0;
    if (s->len == 2 && s->units[0] == (uint16_t)'-' && s->units[1] == (uint16_t)'0') {
        *out = -0.0;
        return 1;
    }
    double d = m_to_number_value(vm, m_ptr_value(s));
    MString* back = m_number_string(d);
    if (back->len != s->len) return 0;
    if (memcmp(back->units, s->units, (size_t)s->len * sizeof(uint16_t)) != 0)
        return 0;
    *out = d;
    return 1;
}

/* IsValidIntegerIndex + TypedArrayGetElement (spec 7.1.24 / 10.4.5.17):
 * canonical-numeric keys resolve in the exotic arm — integer, not
 * negative-zero, in bounds, else undefined; NaN/Infinity/non-integers
 * never reach the prototype chain */
MValue ta_canonical_get(VM* vm, MTypedArray* t, MString* name) {
    double cn;
    if (!canonical_numeric_string(vm, name, &cn)) return M_HOLE; /* not canonical */
    if (isnan(cn) || !isfinite(cn)) return M_UNDEFINED;
    if (cn != 0.0 && trunc(cn) != cn) return M_UNDEFINED; /* 1.1, -2.5 … */
    if (cn < 0.0) return M_UNDEFINED;                     /* true negatives */
    if (cn == 0.0 && signbit(cn)) return M_UNDEFINED;     /* the -0 law */
    if (cn >= (double)t->length) return M_UNDEFINED;      /* out of bounds */
    return m_number_value(m_ta_get(t, (uint32_t)cn));
}

MValue m_key_to_string(VM* vm, MValue key) {
    /* spec 7.1.14 ToPropertyKey: strings and symbols pass through
     * (symbols by identity); everything else runs the throwing
     * OrdinaryToPrimitive protocol (hint String — a null-proto object
     * with no toString/valueOf throws TypeError, node-true) and the
     * result stringifies. Stale callers must branch on m_is_sym
     * before the m_as_string cast. */
    if (m_is_string(key)) return key;
    if (m_is_sym(key)) return key;
    MValue prim = m_vm_to_primitive(vm, key, 2); /* string hint */
    if (m_is_sym(prim)) return prim;
    if (m_is_string(prim)) return prim;
    return m_ptr_value(m_value_string(prim));
}

/* value-keyed property protocol front doors (defined below get_index's
 * family): symbol keys route to the identity tier, strings to the
 * MString*-keyed paths */
MValue get_prop_key(VM* vm, MValue obj, MValue key);
static void set_index_attrs(VM* vm, MValue obj, MValue key, MValue val,
                     uint8_t forceAttrs);
/* the array-typed [[Prototype]] hop of OrdinarySet (mint_proto_link) —
 * 0: hop silent, keep walking; 1: the hop owned the write (setter fired
 * — caller returns immediately; the getter-only case already threw);
 * 2: inherited writable data (or an empty hop past a bare element) —
 * the own shadow wins (caller breaks and mints). Index keys check the
 * hop's idxAttrs tier (accessor fires against the receiver per spec
 * [[Set]], non-writable index data blocks, bare present elements are
 * writable); named keys check the hop's named layer the same way.
 * Spec OrdinarySet threads the receiver through — never the hop */
int proto_hop_arr_set(VM* vm, MValue receiver, MArray* a,
                             MValue key, MValue val);
static void set_prop_key(VM* vm, MValue obj, MValue key, MValue val,
                         uint8_t forceAttrs);
static MValue delete_prop_key(VM* vm, MValue obj, MValue key);
static MValue symbol_get(VM* vm, MValue obj, MValue key);
/* the symbol walk over a value chain (any start value) — every hop
 * kind, with the original receiver for accessor calls; used when a
 * per-instance runtime retarget (the named-store __proto__ slot)
 * shadows the intrinsic symbol facet */
MValue symbol_value_walk(VM* vm, MValue receiver, MValue start,
                                MValue key) {
    int pd = 0;
    for (MValue cur = start; cur != M_NULL && cur != M_UNDEFINED &&
                             pd < 64;
         pd++, cur = m_next_proto_value(vm, cur)) {
        MObject* p = NULL;
        if (m_is_obj(cur)) p = m_as_obj(cur);
        else if (m_is_fn(cur)) {
            FnProp* q = fnprops_find(m_as_fn(cur));
            if (q && q->props) p = q->props;
        } else if (m_is_arr(cur)) p = m_as_arr(cur)->named;
        else if (m_is_promise(cur)) p = m_as_promise(cur)->named;
        else if (m_is_typedarray(cur)) p = m_as_typedarray(cur)->named;
        else if (m_is_arraybuffer(cur)) p = m_as_arraybuffer(cur)->named;
        else if (m_is_dataview(cur)) p = m_as_dataview(cur)->named;
        if (!p) continue; /* no named store in this model — hop through */
        MValue* slot = m_object_find(p, key);
        if (slot) return *slot;
        MAccessor* acc = m_object_find_accessor(p, key);
        if (acc) return acc->get != M_UNDEFINED
            ? m_call_value(vm, acc->get, receiver, NULL, 0)
            : M_UNDEFINED;
    }
    return M_UNDEFINED;
}
/* the marked own-__proto__ slot on a carrier store: the runtime
 * retarget (any Object or null) shadowing the intrinsic facets */
int carrier_wire_value(MObject* named, MValue* out) {
    if (!named) return 0;
    MValue wk = m_ptr_value(m_string_ascii("__proto__"));
    MValue* wslot = m_object_find(named, wk);
    if (!wslot) return 0;
    int isAccW = 0;
    uint8_t atW = m_object_own_attrs(named, wk, &isAccW);
    if (isAccW) return 0; /* an ordinary own accessor — not the wire */
    if (!(atW & MP_PROTO_SLOT)) return 0;
    *out = *wslot;
    return 1;
}
static MValue symbol_get(VM* vm, MValue obj, MValue key) {
    return symbol_get_recv(vm, obj, obj, key);
}

static void symbol_set(VM* vm, MValue obj, MValue key, MValue val,
                       uint8_t forceAttrs);
static MValue symbol_delete(VM* vm, MValue obj, MValue key);
char* symbol_render(MValue key);
/* resolve the record store for a [[Prototype]] hop of any kind —
 * MObject hops answer themselves, fn hops their fnprops side-object,
 * every exotic carrier hop its named store. Returns 1 when a store
 * exists (*out set), 0 otherwise — hop through. The walks never
 * reinterpret-cast a non-Object value to MObject* (the runtime wires
 * make ta/ab/dv/promise/Set/Map/Buffer legal retargets) */
int chain_hop_records(MValue cur, MObject** out) {
    if (m_is_obj(cur)) { *out = m_as_obj(cur); return 1; }
    if (m_is_fn(cur)) {
        FnProp* q = fnprops_find(m_as_fn(cur));
        if (q && q->props) { *out = q->props; return 1; }
        return 0;
    }
    MObject* named = NULL;
    if (m_is_arr(cur)) named = m_as_arr(cur)->named;
    else if (m_is_promise(cur)) named = m_as_promise(cur)->named;
    else if (m_is_typedarray(cur)) named = m_as_typedarray(cur)->named;
    else if (m_is_arraybuffer(cur)) named = m_as_arraybuffer(cur)->named;
    else if (m_is_dataview(cur)) named = m_as_dataview(cur)->named;
    if (named) { *out = named; return 1; }
    return 0; /* no named store in this model — hop through */
}

/* object.c's fa_set_length walks chains too — same law, callable form */
MObject* chain_hop_named(VM* vm, MValue cur) {
    (void)vm;
    MObject* out = NULL;
    if (chain_hop_records(cur, &out)) return out;
    return NULL;
}


void require_obj_readable(VM* vm, MValue obj, MString* name) {
    if (obj == M_UNDEFINED)
        m_throw_named(vm, "TypeError",
                      "Cannot read properties of undefined (reading '%s')",
                      m_str_utf8dup(name));
    if (obj == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot read properties of null (reading '%s')",
                      m_str_utf8dup(name));
}


/* the array index read intercept: an accessor descriptor on
 * the index answers (a getter-less pair yields undefined, spec [[Get]]);
 * returns 1 when it handled the read */
int array_index_accessor_get(VM* vm, MValue self, MArray* a,
                                    uint32_t idx, MValue* out) {
    if (!a->idxAttrs) return 0;
    char ib[16];
    snprintf(ib, sizeof ib, "%u", idx);
    MAccessor* acc =
        m_object_find_accessor(a->idxAttrs, m_ptr_value(m_string_ascii(ib)));
    if (!acc) return 0;
    *out = acc->get != M_UNDEFINED ? m_call_value(vm, acc->get, self, NULL, 0)
                                  : M_UNDEFINED;
    return 1;
}

/* the container protocol's [[GetPrototypeOf]] walk: user props on a
 * kind-prototype chain (`Array.prototype.myMethod`) — memoized globals,
 * since host_global_index is a linear scan of the registry table */
#define KIND_PROTO_MAX 32
static const char* s_wp[KIND_PROTO_MAX]; /* 0/null = free slot */
static MObject* s_kp_cache[KIND_PROTO_MAX];
MObject* kind_proto_obj(VM* vm, const char* globalName) {
    for (int i = 0; i < KIND_PROTO_MAX; i++) {
        if (s_wp[i] == globalName) return s_kp_cache[i];   /* interned: exact match */
        if (s_wp[i] && strcmp(s_wp[i], globalName) == 0) { /* match by content */
            s_wp[i] = globalName;                          /* canonicalize to the interned one */
            return s_kp_cache[i];
        }
    }
    for (int i = 0; i < KIND_PROTO_MAX; i++) {
        if (s_wp[i]) continue;
        int gi = host_global_index(globalName);
        if (gi < 0 || !m_is_fn(vm->globals[gi])) { s_wp[i] = globalName; s_kp_cache[i] = NULL; return NULL; }
        FnProp* p = fnprops_find(m_as_fn(vm->globals[gi]));
        s_wp[i] = globalName;
        s_kp_cache[i] = p ? p->proto : NULL;
        return s_kp_cache[i];
    }
    return NULL; /* table full: resolution degrades to the segment, never crashes */
}

/* the intrinsic's shared prototype — the Int8Array kind
 * proto's own .proto (node: %TypedArray.prototype%); memoized once
 * (the kind protos are immutable after boot). The records there are
 * the truth for the typed-array shared methods */
MObject* ta_shared_proto(VM* vm) {
    static MObject* cached = NULL;
    if (!cached) {
        int gi = host_global_index("Int8Array");
        MValue gv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
        if (m_is_fn(gv)) {
            FnProp* p = fnprops_find(m_as_fn(gv));
            MObject* kp = p && p->proto ? p->proto : NULL;
            cached = kp ? kp->proto : NULL;
        }
    }
    return cached;
}

/* walk a kind-prototype chain for a string key; `this` = the original
 * receiver. Returns 1 when resolved (accessors invoked), 0 otherwise —
 * the arm's own segment/trio logic serves as the fallback */
int kind_proto_get(VM* vm, MValue original, MObject* start,
                          MString* name, MValue* out) {
    /* a per-instance [[Prototype]] override (subclassed
     * natives) opens the walk instead of the kind singleton */
    { MObject* ov = m_special_proto_override(original);
      if (ov) start = ov; }
    for (MObject* o = start; o; o = o->proto) {
        MAccessor* acc = m_object_find_accessor(o, m_ptr_value(name));
        if (acc) {
            if (acc->get == M_UNDEFINED) { *out = M_UNDEFINED; return 1; }
            *out = m_call_value(vm, acc->get, original, NULL, 0);
            return 1;
        }
        MValue* slot = m_object_find(o, m_ptr_value(name));
        if (slot) { *out = *slot; return 1; }
    }
    return 0;
}

int m_vm_native_construct(VM* vm) {
    return vm->nativeConstruct;
}

/* Object.prototype.toString's fn faces — JS generator closures
 * tag per node ([object GeneratorFunction] / [object AsyncGenerator-
 * Function]); natives and ordinary closures answer [object Function] */
const char* m_vm_genfn_tag(VM* vm, MValue v) {
    if (!m_is_fn(v)) return NULL;
    MFn* f = m_as_fn(v);
    if (f->idx & MFN_NATIVE) return NULL;
    if (!vm->root || f->idx >= vm->root->functionsCount) return NULL;
    FnDef* def = &vm->root->functions[f->idx];
    if (!def->isGenerator) return NULL;
    return def->isAsync ? "[object AsyncGeneratorFunction]"
                        : "[object GeneratorFunction]";
}

struct MObject* m_vm_kind_proto(VM* vm, const char* globalName) {
    return kind_proto_obj(vm, globalName);
}

MObject* m_date_proto(VM* vm) {
    int gi = host_global_index("Date");
    if (gi < 0 || !m_is_fn(vm->globals[gi])) return NULL;
    FnProp* p = fnprops_find(m_as_fn(vm->globals[gi]));
    return p ? p->proto : NULL;
}

MValue get_prop_walk(VM* vm, MValue receiver, MValue obj, MString* name) {
    /* the String-wrapper exotic face: own synthesized indices/length —
     * only the start-of-walk object, and only when it is a wrapper */
    if (m_is_obj(obj)) {
        MObject* o = m_as_obj(obj);
        MValue* primSlot = m_object_find(o, m_ptr_value(m_wrapper_prim_key()));
        if (primSlot && m_is_string(*primSlot)) {
            MString* p = m_as_string(*primSlot);
            if (name_is(name, "length"))
                return m_number_value((double)p->len);
            uint32_t ix;
            if (m_key_to_index(m_ptr_value(name), &ix) && ix < p->len)
                return m_ptr_value(m_string_units(p->units + ix, 1));
        }
    }
    MValue cur = obj;
    for (int depth = 0; depth < 64; depth++) {
        if (m_is_fn(cur))
            /* a fn-typed [[Prototype]] hop: the fn arm resolves
             * with the original receiver (spec [[Get]]) */
            return get_fn_prop_recv(vm, receiver, m_as_fn(cur), name);
        if (m_is_arr(cur)) {
            /* an array-typed [[Prototype]] hop (or the receiver hop on
             * an array) — OrdinaryGet: the hop's own layer (named
             * accessors/slots, index accessors/elements) answers with
             * the original receiver per spec */
            MArray* ha = m_as_arr(cur);
            if (ha->named) {
                MAccessor* nacc = m_object_find_accessor(
                    ha->named, m_ptr_value(name));
                if (nacc)
                    return nacc->get != M_UNDEFINED
                               ? m_call_value(vm, nacc->get, receiver,
                                              NULL, 0)
                               : M_UNDEFINED;
                MValue* nslot = m_object_find(ha->named,
                                              m_ptr_value(name));
                if (nslot) return *nslot;
            }
            uint32_t hix;
            if (m_key_to_index(m_ptr_value(name), &hix)) {
                if (ha->idxAttrs) {
                    char ib[16];
                    snprintf(ib, sizeof ib, "%u", hix);
                    MAccessor* hia = m_object_find_accessor(
                        ha->idxAttrs, m_ptr_value(m_string_ascii(ib)));
                    if (hia)
                        return hia->get != M_UNDEFINED
                                   ? m_call_value(vm, hia->get, receiver,
                                                  NULL, 0)
                                   : M_UNDEFINED;
                }
                if (m_array_has(ha, hix))
                    return m_array_get(ha, hix);
            }
            if (name_is(name, "length"))
                return m_number_value((double)ha->len);
            if (name_is(name, "constructor"))
                return prim_constructor(vm, "Array");
            cur = m_next_proto_value(vm, cur);
            if (cur == M_NULL || cur == M_UNDEFINED) break;
            continue;
        }
        if (m_is_promise(cur) || m_is_typedarray(cur) ||
            m_is_arraybuffer(cur) || m_is_dataview(cur)) {
            /* an exotic [[Prototype]] hop (a promise/view used as a
             * [[Prototype]]) — the carrier named layer answers; the
             * internal slots never materialize. A typed-array hop's
             * in-bounds canonical indices answer through the exotic
             * law; canonical-but-absent indices are absent descriptors
             * (the chain continues per OrdinaryGet) — except at the
             * receiver position, where the own exotic GetLaw answers
             * undefined outright (spec 10.4.5.5) */
            MTypedArray* taHop = m_is_typedarray(cur) ? m_as_typedarray(cur) : NULL;
            if (taHop) {
                uint32_t ix2;
                if (m_key_to_index(m_ptr_value(name), &ix2)) {
                    MValue c = ta_canonical_get(vm, taHop, name);
                    if (c != M_HOLE) {
                        if (c != M_UNDEFINED || cur == obj) return c;
                        /* absent canonical index at a proto hop —
                         * the chain continues */
                    }
                }
            }
            MObject* carrier = m_is_promise(cur) ? m_as_promise(cur)->named
                : m_is_typedarray(cur) ? m_as_typedarray(cur)->named
                : m_is_arraybuffer(cur) ? m_as_arraybuffer(cur)->named
                                         : m_as_dataview(cur)->named;
            if (carrier) {
                MAccessor* nacc = m_object_find_accessor(
                    carrier, m_ptr_value(name));
                if (nacc)
                    return nacc->get != M_UNDEFINED
                               ? m_call_value(vm, nacc->get, receiver,
                                              NULL, 0)
                               : M_UNDEFINED;
                MValue* nslot = m_object_find(carrier,
                                              m_ptr_value(name));
                if (nslot) return *nslot;
            }
            cur = m_next_proto_value(vm, cur);
            if (cur == M_NULL || cur == M_UNDEFINED) break;
            continue;
        }
        if (m_is_set(cur) || m_is_map(cur)) {
            /* no named store in this model — hop straight through */
            cur = m_next_proto_value(vm, cur);
            if (cur == M_NULL || cur == M_UNDEFINED) break;
            continue;
        }
        if (!m_is_obj(cur)) break; /* no other kinds chain in this model */
        MObject* oo = m_as_obj(cur);
        MAccessor* acc = m_object_find_accessor(oo, m_ptr_value(name));
        if (acc) {
            if (acc->get == M_UNDEFINED) return M_UNDEFINED;
            /* this = the original receiver, per spec — a prototype
             * getter sees the instance, not the methods object */
            return m_call_value(vm, acc->get, receiver, NULL, 0);
        }
        MValue* slot = m_object_find(oo, m_ptr_value(name));
        if (slot) return *slot;
        cur = m_next_proto_value(vm, cur);
        if (cur == M_NULL || cur == M_UNDEFINED) break;
    }
    /* (the canonical Object.prototype MObject record walk above is
     * the truth; a deleted intrinsic reads undefined, node-true) */
    return M_UNDEFINED; /* missing -> undefined, per spec reads */
}

/* wire check for the intrinsic fast paths: does this receiver
 * carry a per-instance runtime retarget (carrier named store with an
 * MP_PROTO_SLOT __proto__)? When it does, spec OrdinaryGet resolves
 * the chain first — the intrinsic figure accessors must defer to
 * get_prop_walk, which honors the wire for every hop kind (a
 * retarget shadows .length/.byteLength/
 * .then/.buffer and even the null wire erases the chain). */
int carrier_wire_present(MValue v) {
    MObject* carrier = NULL;
    if (m_is_arr(v)) carrier = m_as_arr(v)->named;
    else if (m_is_promise(v)) carrier = m_as_promise(v)->named;
    else if (m_is_typedarray(v)) carrier = m_as_typedarray(v)->named;
    else if (m_is_arraybuffer(v)) carrier = m_as_arraybuffer(v)->named;
    else if (m_is_dataview(v)) carrier = m_as_dataview(v)->named;
    if (!carrier) return 0;
    MValue wk = m_ptr_value(m_string_ascii("__proto__"));
    if (m_object_find_accessor(carrier, wk)) return 0; /* own accessor, not the wire */
    MValue* wslot = m_object_find(carrier, wk);
    if (!wslot) return 0;
    int isAcc = 0;
    uint8_t at = m_object_own_attrs(carrier, wk, &isAcc);
    return !isAcc && (at & MP_PROTO_SLOT);
}


static MValue get_prop(VM* vm, MValue obj, MString* name) {
    return get_prop_recv(vm, obj, obj, name);
}

static MValue get_index(VM* vm, MValue obj, MValue key) {
    return get_index_recv(vm, obj, obj, key);
}

/* the assignment-bracket read: [obj, key] -> { value, coercedKey } —
 * ToPropertyKey runs once, after the base's unreadability check
 * (spec GetValue order — the same order OP_GET_INDEX uses); the caller
 * reuses the coerced key so the paired SET_INDEX never re-runs it */
static MValue get_index_keepkey(VM* vm, MValue obj, MValue key, MValue* outKey) {
    if (obj == M_UNDEFINED || obj == M_NULL) {
        if (m_is_sym(key)) {
            require_obj_readable(vm, obj, m_string_ascii(symbol_render(key)));
        } else {
            require_obj_readable(vm, obj, m_value_string(key));
        }
        /* require_obj_readable throws; unreachable */
        *outKey = M_UNDEFINED;
        return M_UNDEFINED;
    }
    MValue ks = m_key_to_string(vm, key);
    *outKey = ks;
    return get_index(vm, obj, ks); /* ks is string/sym: every arm passes through */
}

/* the array index write guard : returns 1 when an accessor
 * pair intercepted the write (the caller must not touch items[]),
 * otherwise validates non-writable indexes and frozen-length growth —
 * node-probed strict truths, the '[object Array]' face */
int m_array_write_guard(VM* vm, MArray* a, uint32_t idx,
                        MValue val) {
    char ib[16];
    snprintf(ib, sizeof ib, "%u", idx);
    if (a->idxAttrs) {
        MValue kv = m_ptr_value(m_string_ascii(ib));
        MAccessor* acc = m_object_find_accessor(a->idxAttrs, kv);
        if (acc) {
            if (acc->set != M_UNDEFINED) {
                MValue argv1[1] = {val};
                m_call_value(vm, acc->set, m_arr_value(a), argv1, 1);
                return 1; /* the setter intercepted the write */
            }
            /* spec OrdinarySet on a getter-only pair yields false —
             * the strict universe surfaces TypeError (node-true) */
            m_throw_named(vm, "TypeError",
                          "Cannot set property %s of #<Array> which "
                          "has only a getter", ib);
        }
        MValue* mirror = m_object_find(a->idxAttrs, kv);
        if (mirror) { /* a data descriptor on this index */
            int isAcc;
            uint8_t at = m_object_own_attrs(a->idxAttrs, kv, &isAcc);
            if (!(at & MP_WRITABLE)) {
                char* em = m_str_utf8dup(m_string_ascii(ib));
                m_throw_named(vm, "TypeError",
                              "Cannot assign to read only property '%s' "
                              "of object '[object Array]'", em);
            }
            *mirror = val; /* keep the mirror true (gOPD reads it) */
        }
    }
    if (idx >= a->len) {
        /* growth past a sealed/frozen array: node lets the extensible
         * face speak first for freeze/seal/preventExtensions (the
         * element Set throws "Cannot add property"), and only a plain
         * defineProperty-frozen length answers with the length face */
        if (a->noExtend)
            m_throw_named(vm, "TypeError",
                          "Cannot add property %s, object is not extensible",
                          ib);
        if (a->lenRO)
            m_throw_named(vm, "TypeError",
                          "Cannot assign to read only property 'length' "
                          "of object '[object Array]'");
        return 0;
    }
    if (!m_array_has(a, idx)) { /* a hole: an absent own prop */
        if (a->noExtend)
            m_throw_named(vm, "TypeError",
                          "Cannot add property %s, object is not extensible",
                          ib);
    }
    return 0;
}

/* — the named store —
 * an exotic receiver's named/symbol own layer: lazily minted, chained
 * onto the kind-prototype (Array | Promise) so the ordinary Set/Get
 * machinery fires inherited accessors against the receiver. The
 * store's extensible bit mirrors the receiver's seal. */
static MObject** carrier_slot(MValue recv) {
    if (m_is_arr(recv)) return &m_as_arr(recv)->named;
    if (m_is_promise(recv)) return &m_as_promise(recv)->named;
    if (m_is_typedarray(recv)) return &m_as_typedarray(recv)->named;
    if (m_is_dataview(recv)) return &m_as_dataview(recv)->named;
    if (m_is_arraybuffer(recv)) return &m_as_arraybuffer(recv)->named;
    return NULL;
}
uint8_t carrier_no_extend(MValue recv) {
    if (m_is_arr(recv)) return m_as_arr(recv)->noExtend;
    if (m_is_promise(recv)) return m_as_promise(recv)->noExtend;
    if (m_is_typedarray(recv)) return m_as_typedarray(recv)->noExtend;
    if (m_is_dataview(recv)) return m_as_dataview(recv)->noExtend;
    if (m_is_arraybuffer(recv)) return m_as_arraybuffer(recv)->noExtend;
    /* containers carry no integrity bit in this model — they accept
     * own named props freely (node: Reflect.set(map, 'length', 3)
     * mints) */
    if (m_is_map(recv) || m_is_set(recv)) return 0;
    return 1;
}
const char* carrier_proto_name(MValue recv) {
    if (m_is_arr(recv)) return "Array";
    if (m_is_promise(recv)) return "Promise";
    if (m_is_typedarray(recv)) return m_ta_kind_name(m_as_typedarray(recv)->elemKind);
    if (m_is_dataview(recv)) return "DataView";
    if (m_is_arraybuffer(recv)) return "ArrayBuffer";
    return "Object";
}
MObject* carrier_store(VM* vm, MValue recv, int create) {
    MObject** slot = carrier_slot(recv);
    if (!slot) return NULL;
    uint8_t noExtend = carrier_no_extend(recv);
    if (*slot) {
        if ((*slot)->extensible && noExtend) (*slot)->extensible = 0;
        return *slot;
    }
    if (!create) return NULL;
    MObject* named = m_object_new();
    if (!named) m_fatal("out of memory");
    named->proto = m_vm_kind_proto(vm, carrier_proto_name(recv));
    named->extensible = (uint8_t)!noExtend;
    *slot = named;
    return named;
}
/* the OrdinarySet refusal messages render the blocking object — the
 * descriptor holder. Chain rule for MObject
 * hops: the nearest own 'constructor' fn up the plain chain wins;
 * a ta intrinsic kind-proto hop carries its own non-writable
 * BYTES_PER_ELEMENT — the ctor fn name is the tag and the format is
 * "[object <Kind>]"; the shared %TypedArray.prototype% renders the
 * fixed "[object Object]" (node-probed). Everything else: "#<Ctor>"
 * (plain user objects: #<Object>). */
static void render_blocking_tag(MObject* p, char* buf, size_t bufLen) {
    if (p == sTaSharedProto) {
        snprintf(buf, bufLen, "[object Object]");
        return;
    }
    MObject* cur = p;
    for (int depth = 0; depth < 8 && cur; depth++) {
        MValue key = m_ptr_value(m_key_ascii("constructor"));
        MValue* ctor = m_object_find(cur, key);
        if (ctor && m_is_fn(*ctor)) {
            const char* fn = m_fn_name(m_as_fn(*ctor));
            if (fn && *fn) {
                MValue bpe = m_ptr_value(m_key_ascii("BYTES_PER_ELEMENT"));
                if (depth == 0 && m_object_find(p, bpe))
                    snprintf(buf, bufLen, "[object %s]", fn);
                else
                    snprintf(buf, bufLen, "#<%s>", fn);
                return;
            }
        }
        cur = cur->proto;
    }
    snprintf(buf, bufLen, "#<Object>");
}

/* the carrier-hop form of the same law: a hop through a carrier
 * renders the carrier's own tag — [object <Kind>] for TAs (node
 * renders the blocking instance's tag) */
void render_ordinary_set_blocker(MValue hop, char* buf, size_t bufLen) {
    if (m_is_typedarray(hop)) {
        snprintf(buf, bufLen, "[object %s]",
                 m_ta_kind_name(m_as_typedarray(hop)->elemKind));
        return;
    }
    if (m_is_arraybuffer(hop)) { snprintf(buf, bufLen, "[object ArrayBuffer]"); return; }
    if (m_is_dataview(hop)) { snprintf(buf, bufLen, "[object DataView]"); return; }
    if (m_is_promise(hop)) { snprintf(buf, bufLen, "[object Promise]"); return; }
    if (m_is_arr(hop)) { snprintf(buf, bufLen, "[object Array]"); return; }
    if (m_is_obj(hop)) { render_blocking_tag(m_as_obj(hop), buf, bufLen); return; }
    snprintf(buf, bufLen, "#<Object>"); /* fn-typed hops */
}

void carrier_named_set(VM* vm, MValue self, MValue key, MValue receiver,
                              MValue val, uint8_t forceAttrs);
void carrier_named_set(VM* vm, MValue self, MValue key, MValue receiver,
                              MValue val, uint8_t forceAttrs) {
    MObject* named = carrier_store(vm, self, 1);
    if (!named) return; /* not reached: m_fatal'd at mint */
    /* render the key for messages */
    const char* rname = NULL;
    char* rnameBuf = NULL;
    if (m_is_string(key)) {
        MString* ks = m_as_string(key);
        rnameBuf = malloc(ks->len + 1);
        if (rnameBuf) {
            uint32_t i;
            for (i = 0; i < ks->len && i < 64; i++) {
                uint16_t u = ks->units[i];
                rnameBuf[i] = (u < 128) ? (char)u : '?';
            }
            rnameBuf[i] = 0;
            rname = rnameBuf;
        }
    } else {
        rnameBuf = malloc(16);
        if (rnameBuf) { snprintf(rnameBuf, 16, "Symbol()"); rname = rnameBuf; }
    }
    MAccessor* own = m_object_find_accessor(named, key);
    if (own) {
        if (own->set != M_UNDEFINED) {
            MValue argv1[1] = {val};
            m_call_value(vm, own->set, receiver, argv1, 1);
            free(rnameBuf);
            return;
        }
        char btag[96];
        render_ordinary_set_blocker(self, btag, sizeof btag);
        m_throw_named(vm, "TypeError",
                      "Cannot set property %s of %s which has only "
                      "a getter", rname ? rname : "?", btag);
    }
    MValue* slot = m_object_find(named, key);
    if (slot) {
        int isAcc;
        uint8_t at = m_object_own_attrs(named, key, &isAcc);
        if (!(at & MP_WRITABLE) && !forceAttrs) {
            char btag[96];
            render_ordinary_set_blocker(self, btag, sizeof btag);
            m_throw_named(vm, "TypeError",
                          "Cannot assign to read only property '%s' of "
                          "object '%s'", rname ? rname : "?", btag);
        }
        *slot = val;
        if (forceAttrs) m_object_set_attrs(named, key, forceAttrs);
        free(rnameBuf);
        return;
    }
    /* inherited accessor fires against the receiver; inherited
     * non-writable data blocks the shadow — every hop kind, opening
     * on the per-instance retarget when one is set (the named store
     * __proto__ slot wins over the minted kind-proto chain) */
    {
        int hpd = 0;
        for (MValue cur = m_next_proto_value(vm, self);
             cur != M_NULL && cur != M_UNDEFINED && hpd < 64;
             hpd++, cur = m_next_proto_value(vm, cur)) {
            MObject* p = NULL;
            if (m_is_fn(cur)) {
                /* a fn-typed [[Prototype]] hop: the fn arm's records
                 * answer with the original receiver (spec [[Set]]) */
                FnProp* q = fnprops_find(m_as_fn(cur));
                if (!q || !q->props) continue;
                p = q->props;
            } else if (m_is_arr(cur)) {
                int h = proto_hop_arr_set(vm, receiver, m_as_arr(cur),
                                          key, val);
                if (h == 1) { free(rnameBuf); return; }
                if (h == 2) break;
                continue;
            } else if (m_is_promise(cur) || m_is_typedarray(cur) ||
                       m_is_arraybuffer(cur) || m_is_dataview(cur)) {
                p = m_is_promise(cur) ? m_as_promise(cur)->named
                  : m_is_typedarray(cur) ? m_as_typedarray(cur)->named
                  : m_is_arraybuffer(cur) ? m_as_arraybuffer(cur)->named
                                           : m_as_dataview(cur)->named;
                if (!p) continue; /* no named store — hop through */
            } else if (m_is_set(cur) || m_is_map(cur) || m_is_buffer(cur)) {
                continue; /* no named store in this model — hop through */
            } else if (m_is_obj(cur)) {
                p = m_as_obj(cur);
            } else {
                continue; /* no other kinds chain in this model */
            }
            MAccessor* inh = m_object_find_accessor(p, key);
            if (inh) {
                if (inh->set != M_UNDEFINED) {
                    MValue argv1[1] = {val};
                    m_call_value(vm, inh->set, receiver, argv1, 1);
                    free(rnameBuf);
                    return;
                }
                char btag[96];
                render_ordinary_set_blocker(cur, btag, sizeof btag);
                m_throw_named(vm, "TypeError",
                              "Cannot set property %s of %s which has "
                              "only a getter", rname ? rname : "?", btag);
            }
            MValue* pslot = m_object_find(p, key);
            if (pslot) {
                int ia;
                uint8_t at = m_object_own_attrs(p, key, &ia);
                if (!ia && !(at & MP_WRITABLE)) {
                    char btag[96];
                    render_ordinary_set_blocker(cur, btag, sizeof btag);
                    m_throw_named(vm, "TypeError",
                                  "Cannot assign to read only property '%s' "
                                  "of object '%s'", rname ? rname : "?", btag);
                }
                break; /* inherited writable data: own shadow wins */
            }
        }
    }
    if (!named->extensible)
        m_throw_named(vm, "TypeError",
                      "Cannot add property %s, object is not extensible",
                      rname ? rname : "?");
    m_object_set(named, key, val);
    if (forceAttrs) m_object_set_attrs(named, key, forceAttrs);
    free(rnameBuf);
}

/* — the named store —
 * an array's named/symbol own layer: lazily minted, chained onto the
 * Array kind-prototype (Array < Object) so the ordinary Set/Get
 * machinery fires inherited accessors against the array receiver. The
 * store's extensible bit mirrors the array's seal. */
static MObject* array_named_store(VM* vm, MArray* a, int create) {
    return carrier_store(vm, m_arr_value(a), create);
}
/* OrdinarySet for a named/symbol key on an array (receiver = the
 * array): own descriptor wins (accessor fires / read-only throws),
 * else the chain (Array < Object) fires inherited accessors / blocks
 * on inherited non-writable data, else a fresh W|E|C record is minted.
 * Spec OrdinarySetWithOwnDescriptor semantics on the named layer. */
void array_named_set(VM* vm, MArray* a, MValue key, MValue receiver,
                            MValue val, uint8_t forceAttrs) {
    carrier_named_set(vm, m_arr_value(a), key, receiver, val, forceAttrs);
}
void m_array_named_set(VM* vm, MArray* a, MValue key, MValue receiver,
                       MValue val, uint8_t forceAttrs) {
    array_named_set(vm, a, key, receiver, val, forceAttrs);
}
MObject* m_array_named_store(VM* vm, MArray* a, int create) {
    return array_named_store(vm, a, create);
}
/* — the named delete —
 * 1 when the key resolved own (deleted, or refused on the
 * descriptor law's non-configurable face), 0 when absent. */
static int carrier_named_delete(VM* vm, MValue recv, MValue key, char* rname,
                                const char* rtag) {
    MObject* named = carrier_store(vm, recv, 0);
    if (!named) return 0;
    if (!m_object_find(named, key) &&
        !m_object_find_accessor(named, key))
        return 0;
    int isAcc;
    uint8_t at = m_object_own_attrs(named, key, &isAcc);
    if (!(at & MP_CONFIGURABLE))
        m_throw_named(vm, "TypeError",
                      "Cannot delete property '%s' of %s",
                      rname, rtag);
    m_object_delete(named, key);
    return 1;
}
static int array_named_delete(VM* vm, MArray* a, MValue key, char* rname) {
    MObject* named = a->named;
    if (!named) return 0;
    return carrier_named_delete(vm, m_arr_value(a), key, rname,
                                "[object Array]");
}

void m_carrier_named_set(VM* vm, MValue self, MValue key, MValue receiver,
                      MValue val, uint8_t forceAttrs) {
    carrier_named_set(vm, self, key, receiver, val, forceAttrs);
}

/* the slice-ceiling vs integrity order: an index beyond
 * ARRAY_MAX_LEN that would add an own property is the extensible-face
 * TypeError on a non-extensible array and the read-only-length
 * TypeError on a defineProperty-frozen length — the integrity law
 * wins over the density ceiling (node-true on every strict path) */
void arr_ceiling_or_integrity(VM* vm, MArray* a, uint32_t idx) {
    if (idx >= a->len) {
        if (a->lenRO)
            m_throw_named(vm, "TypeError",
                          "Cannot assign to read only property 'length' "
                          "of object '[object Array]'");
        if (a->noExtend)
            m_throw_named(vm, "TypeError",
                          "Cannot add property %u, object is not "
                          "extensible",
                          idx);
    }
    m_throw_named(vm, "RangeError", "index exceeds slice ceiling");
}


static void set_prop(VM* vm, MValue obj, MString* name, MValue val,
                    uint8_t forceAttrs) {
    set_prop_recv(vm, obj, obj, name, val, forceAttrs);
}

/* walk a receiver's [[Prototype]] chain for a canonical
 * index — every hop kind, recursively: MArray hops (their idxAttrs
 * accessor fires with the original receiver; their live element
 * answers), MObject hops (own accessor fires / own slot), MFn hops
 * (fnprops side-object records). `*out` is set and 1 returned when
 * present; 0 otherwise. Spec [[Get]] for absent own indices */
int m_proto_chain_index_get(VM* vm, MValue receiver, uint32_t i,
                                         MValue* out) {
    int pd = 0;
    for (MValue cur = m_next_proto_value(vm, receiver);
         cur != M_NULL && cur != M_UNDEFINED && pd < 64;
         pd++, cur = m_next_proto_value(vm, cur)) {
        char ib[16];
        snprintf(ib, sizeof ib, "%u", i);
        MValue kv = m_ptr_value(m_string_new(ib, (uint32_t)strlen(ib)));
        if (m_is_arr(cur)) {
            MArray* an = m_as_arr(cur);
            MAccessor* hia = an->idxAttrs
                ? m_object_find_accessor(an->idxAttrs, kv) : NULL;
            if (hia) {
                *out = hia->get != M_UNDEFINED
                           ? m_call_value(vm, hia->get, receiver, NULL, 0)
                           : M_UNDEFINED;
                return 1;
            }
            if (m_array_has(an, i)) {
                *out = m_array_get(an, i);
                return 1;
            }
            continue;
        }
        if (m_is_obj(cur)) {
            MObject* co = m_as_obj(cur);
            MAccessor* acc = m_object_find_accessor(co, kv);
            if (acc) {
                *out = acc->get != M_UNDEFINED
                           ? m_call_value(vm, acc->get, receiver, NULL, 0)
                           : M_UNDEFINED;
                return 1;
            }
            MValue* slot = m_object_find(co, kv);
            if (slot) { *out = *slot; return 1; }
            continue;
        }
        if (m_is_fn(cur)) {
            FnProp* q = fnprops_find(m_as_fn(cur));
            if (q && q->props) {
                MAccessor* acc = m_object_find_accessor(q->props, kv);
                if (acc) {
                    *out = acc->get != M_UNDEFINED
                               ? m_call_value(vm, acc->get, receiver, NULL, 0)
                               : M_UNDEFINED;
                    return 1;
                }
                MValue* slot = m_object_find(q->props, kv);
                if (slot) { *out = *slot; return 1; }
            }
            continue;
        }
        if (m_is_typedarray(cur)) {
            /* a typed-array [[Prototype]] hop: an in-bounds canonical
             * index reads through the exotic law; a canonical-but-absent
             * index (oob / non-integral / NaN / negative / -0) is an
             * absent descriptor — OrdinaryGet continues the chain */
            MValue c = ta_canonical_get(vm, m_as_typedarray(cur),
                                        m_as_string(kv));
            if (c != M_HOLE && c != M_UNDEFINED) { *out = c; return 1; }
            MObject* carrier = m_as_typedarray(cur)->named;
            if (carrier) {
                MAccessor* nacc = m_object_find_accessor(carrier, kv);
                if (nacc) {
                    *out = nacc->get != M_UNDEFINED
                               ? m_call_value(vm, nacc->get, receiver, NULL, 0)
                               : M_UNDEFINED;
                    return 1;
                }
                MValue* nslot = m_object_find(carrier, kv);
                if (nslot) { *out = *nslot; return 1; }
            }
            continue;
        }
        if (m_is_promise(cur) || m_is_arraybuffer(cur) ||
            m_is_dataview(cur)) {
            /* an exotic [[Prototype]] hop: internal slots never
             * materialize — the carrier named layer answers */
            MObject* carrier = m_is_promise(cur) ? m_as_promise(cur)->named
                : m_is_arraybuffer(cur) ? m_as_arraybuffer(cur)->named
                                         : m_as_dataview(cur)->named;
            if (carrier) {
                MAccessor* nacc = m_object_find_accessor(carrier, kv);
                if (nacc) {
                    *out = nacc->get != M_UNDEFINED
                               ? m_call_value(vm, nacc->get, receiver, NULL, 0)
                               : M_UNDEFINED;
                    return 1;
                }
                MValue* nslot = m_object_find(carrier, kv);
                if (nslot) { *out = *nslot; return 1; }
            }
            continue;
        }
        if (m_is_buffer(cur)) {
            /* a Buffer [[Prototype]] hop: node serves buf[i] = byte —
             * mirror the own-arm's law through the chain */
            MBuffer* b = m_as_buffer(cur);
            if (i < b->data->len) {
                *out = m_number_value((double)(uint8_t)b->data->units[i]);
                return 1;
            }
            continue;
        }
    }
    return 0;
}


int proto_hop_arr_set(VM* vm, MValue receiver, MArray* a,
                             MValue key, MValue val) {
    uint32_t ix;
    if (m_is_string(key) &&
        m_string_eq_ascii(m_as_string(key), "length")) {
        /* the hop's live length is an own W|nc data descriptor — the
         * spec walk lets the own shadow win before reaching the kind face
         * (the carrier's own length is w:false and would refuse) */
        if (a->idxAttrs) {
            MAccessor* lacc = m_object_find_accessor(a->idxAttrs, key);
            if (lacc) {
                if (lacc->set == M_UNDEFINED)
                    m_throw_named(vm, "TypeError",
                                  "Cannot set property length of [object Array] "
                                  "which has only a getter");
                MValue argv[1] = {val};
                m_call_value(vm, lacc->set, receiver, argv, 1);
                return 1;
            }
            MValue* ldslot = m_object_find(a->idxAttrs, key);
            if (ldslot) {
                int ia;
                uint8_t at = m_object_own_attrs(a->idxAttrs, key, &ia);
                if (!ia && !(at & MP_WRITABLE))
                    m_throw_named(vm, "TypeError",
                                  "Cannot assign to read only property 'length' "
                                  "of object '[object Array]'");
            }
        }
        return 2;
    }
    if (m_key_to_index(key, &ix)) {
        if (a->idxAttrs) {
            MAccessor* acc = m_object_find_accessor(a->idxAttrs, key);
            if (acc) {
                if (acc->set == M_UNDEFINED)
                    m_throw_named(vm, "TypeError",
                                  "Cannot set property %s of [object Array] "
                                  "which has only a getter",
                                  m_str_utf8dup(m_as_string(key)));
                MValue argv[1] = {val};
                m_call_value(vm, acc->set, receiver, argv, 1);
                return 1;
            }
            MValue* dslot = m_object_find(a->idxAttrs, key);
            if (dslot) {
                int ia;
                uint8_t at = m_object_own_attrs(a->idxAttrs, key, &ia);
                if (!ia && !(at & MP_WRITABLE))
                    m_throw_named(vm, "TypeError",
                                  "Cannot assign to read only property '%s' "
                                  "of object '[object Array]'",
                                  m_str_utf8dup(m_as_string(key)));
                return 2; /* inherited writable index data: shadow wins */
            }
        }
        /* a bare present element is a W|E|C data descriptor — shadow wins */
        if (m_array_has(a, ix)) return 2;
        return 0;
    }
    if (a->named) {
        MAccessor* nacc = m_object_find_accessor(a->named, key);
        if (nacc) {
            if (nacc->set == M_UNDEFINED)
                m_throw_named(vm, "TypeError",
                              "Cannot set property %s of #<Object> "
                              "which has only a getter",
                              m_str_utf8dup(m_as_string(key)));
            MValue argv[1] = {val};
            m_call_value(vm, nacc->set, receiver, argv, 1);
            return 1;
        }
        MValue* nslot = m_object_find(a->named, key);
        if (nslot) {
            int ia;
            uint8_t at = m_object_own_attrs(a->named, key, &ia);
            if (!ia && !(at & MP_WRITABLE))
                m_throw_named(vm, "TypeError",
                              "Cannot assign to read only property '%s' "
                              "of object '#<Object>'",
                              m_str_utf8dup(m_as_string(key)));
            return 2; /* inherited writable named data: shadow wins */
        }
    }
    return 0;
}

void set_index_attrs(VM* vm, MValue obj, MValue key, MValue val,
                     uint8_t forceAttrs) {
    if (m_is_sym(key)) { symbol_set(vm, obj, key, val, forceAttrs); return; }
    (void)vm;
    if (m_is_buffer(obj)) {
        MBuffer* b = m_as_buffer(obj);
        uint32_t i;
        if (m_key_to_index(key, &i)) {
            if (i >= b->data->len)
                m_throw_named(vm, "RangeError", "index out of range on Buffer");
            double d = m_to_number_value(vm, val);
            if (isnan(d)) m_throw_named(vm, "TypeError", "Buffer byte must be a number");
            b->data->units[i] = (uint16_t)((int)d & 0xff); /* byte-string mode */
            return;
        }
        m_throw_named(vm, "TypeError", "cannot create property on Buffer except numeric indices");
    }
    if (m_is_typedarray(obj)) {
        double n;
        if (m_is_canonical_numeric(key, &n)) {
            /* the integer-indexed exotic OrdinarySet: canonical
             * numerics never reach the named layer — valid in-bounds
             * writes through, everything else silently dropped */
            MTypedArray* t = m_as_typedarray(obj);
            double ix = trunc(n);
            if (n == ix && !signbit(n) && ix < (double)t->length)
                m_ta_put(t, (uint32_t)ix, m_to_number_value(vm, val));
            return;
        }
        carrier_named_set(vm, obj, m_is_string(key) ? key : m_ptr_value(m_value_string(key)),
                          obj, val, forceAttrs);
        return;
    }
    if (m_is_arraybuffer(obj)) {
        MValue nk = m_is_string(key) ? key : m_ptr_value(m_value_string(key));
        /* the intrinsic accessors are located by the carrier chain walk */
        carrier_named_set(vm, obj, nk, obj, val,
                          forceAttrs);
        return;
    }
    if (m_is_dataview(obj)) {
        MValue nk = m_is_string(key) ? key : m_ptr_value(m_value_string(key));
        /* the intrinsic accessors are located by the carrier chain walk */
        carrier_named_set(vm, obj, nk, obj, val,
                          forceAttrs);
        return;
    }
    if (m_is_arr(obj)) {
        uint32_t i;
        if (m_key_to_index(key, &i)) {
            MArray* t_ = m_as_arr(obj);
            if (i >= ARRAY_MAX_LEN)
                arr_ceiling_or_integrity(vm, t_, i);
            if (!m_array_write_guard(vm, t_, i, val)) {
                /* spec OrdinarySet for an absent own slot: the
                 * prototype chain may own an accessor — it fires
                 * against the target; getter-only throws in the
                 * strict universe; inherited non-writable data
                 * blocks the shadow */
                int ownSlot = m_array_has(t_, i);
                int ownRecord = 0;
                if (!ownSlot && t_->idxAttrs) {
                    char ib2[16];
                    snprintf(ib2, sizeof ib2, "%u", i);
                    MValue kv = m_ptr_value(m_string_new(ib2,
                                        (uint32_t)strlen(ib2)));
                    if (m_object_find(t_->idxAttrs, kv) ||
                        m_object_find_accessor(t_->idxAttrs, kv))
                        ownRecord = 1;
                }
                if (!ownSlot && !ownRecord) {
                    char ib[16];
                    snprintf(ib, sizeof ib, "%u", i);
                    MValue kv = m_ptr_value(m_string_new(ib, (uint32_t)strlen(ib)));
                    int pd = 0;
                    for (MValue pcur = m_next_proto_value(vm, obj);
                         pcur != M_NULL && pcur != M_UNDEFINED && pd < 64;
                         pd++, pcur = m_next_proto_value(vm, pcur)) {
                        MObject* p;
                        if (m_is_fn(pcur)) {
                            FnProp* q = fnprops_find(m_as_fn(pcur));
                            if (!q || !q->props) continue;
                            p = q->props;
                        } else if (m_is_arr(pcur)) {
                            int h = proto_hop_arr_set(vm, obj, m_as_arr(pcur),
                                                      kv, val);
                            if (h == 1) return;
                            if (h == 2) break;
                            continue;
                        } else if (!chain_hop_records(pcur, &p)) continue;
                        MAccessor* inh = m_object_find_accessor(p, kv);
                        if (inh) {
                            if (inh->set != M_UNDEFINED) {
                                MValue argv1[1] = {val};
                                m_call_value(vm, inh->set, obj, argv1, 1);
                                return;
                            }
                            m_throw_named(vm, "TypeError",
                                          "Cannot set property %s of "
                                          "#<Object> which has only a getter",
                                          ib);
                        }
                        MValue* pslot = m_object_find(p, kv);
                        if (pslot) {
                            int ia;
                            uint8_t at = m_object_own_attrs(p, kv, &ia);
                            if (!ia && !(at & MP_WRITABLE))
                                m_throw_named(vm, "TypeError",
                                              "Cannot assign to read "
                                              "only property '%s' of "
                                              "object '#<Object>'", ib);
                            break; /* inherited writable data: own shadow wins */
                        }
                    }
                }
                m_array_set(t_, i, val);
            }
            return;
        }
        set_prop_key(vm, obj, m_key_to_string(vm, key), val, forceAttrs); /* "length" etc */
        return;
    }
    if (m_is_obj(obj)) {
        /* computed o[k]=v is OrdinarySet: route the obj arm's guards
         * (readonly, proto walk) instead of resetting attrs */
        set_prop_key(vm, obj, m_key_to_string(vm, key), val, forceAttrs);
        return;
    }
    if (m_is_fn(obj)) {
        /* function receivers share set_prop's fn arm: statics install
         * (computed static members land here), the prototype registry,
         * everything it knows */
        set_prop_key(vm, obj, m_key_to_string(vm, key), val, forceAttrs);
        return;
    }
    if (m_is_set(obj))
        m_throw_named(vm, "TypeError",
                      "Cannot create properties on a Set (Mikro profile)");
    if (m_is_map(obj))
        m_throw_named(vm, "TypeError",
                      "Cannot create properties on a Map (Mikro profile)");
    if (obj == M_UNDEFINED || obj == M_NULL)
        m_throw_named(vm, "TypeError", "Cannot set properties of undefined");
    m_throw_named(vm, "TypeError",
                  "Cannot create property on primitive (strict mode)");
}

void set_index(VM* vm, MValue obj, MValue key, MValue val) {
    set_index_attrs(vm, obj, key, val, 0);
}

/* delete <ref>: ordinary-object own-property removal. The engine models no
 * configurability, so ordinary properties are always deletable (a spec
 * deviation, documented); the array 'length' key is the one non-configurable
 * property the slice still throws on, matching the strict-mode spec rule.
 * Arrays have no holes — delete arr[i] leaves `undefined` (deviation). */
static MValue delete_prop(VM* vm, MValue obj, MString* name) {
    if (m_is_obj(obj)) {
        MObject* ob = m_as_obj(obj);
        /* spec String exotic object: own integer indices and own
         * "length" are non-configurable — strict delete throws
         * (the strict universe's OrdinaryDelete-false law) */
        {
            MValue* primSlot = m_object_find(ob,
                                             m_ptr_value(m_wrapper_prim_key()));
            if (primSlot && m_is_string(*primSlot)) {
                if (name_is(name, "length"))
                    m_throw_named(vm, "TypeError",
                                  "Cannot delete property 'length' of "
                                  "[object String]");
                uint32_t ix;
                if (m_key_to_index(m_ptr_value(name), &ix) &&
                    ix < (uint32_t)m_as_string(*primSlot)->len) {
                    char ib[16];
                    snprintf(ib, sizeof ib, "%u", ix);
                    m_throw_named(vm, "TypeError",
                                  "Cannot delete property '%s' of "
                                  "[object String]", ib);
                }
            }
        }
        MValue k = m_ptr_value(name);
        if (m_object_find(ob, k) || m_object_find_accessor(ob, k)) {
            /* the descriptor tier: non-configurable own props refuse
             * deletion — the probe battery pinned node's message */
            int isAcc;
            uint8_t at = m_object_own_attrs(ob, k, &isAcc);
            if (!(at & MP_CONFIGURABLE))
                m_throw_named(vm, "TypeError",
                              "Cannot delete property '%s' of #<Object>",
                              m_str_utf8dup(name));
        }
        m_object_delete(ob, k);
        return M_TRUE;
    }
    if (m_is_fn(obj)) {
        FnProp* p = fnprops_find(m_as_fn(obj));
        if (p && p->props) {
            MValue k2 = m_ptr_value(name);
            if (m_object_find(p->props, k2) ||
                m_object_find_accessor(p->props, k2)) {
                int isAcc2;
                uint8_t at2 = m_object_own_attrs(p->props, k2, &isAcc2);
                /* a tombstone is not a live record — it carries no
                 * configurable bit and must never block a re-delete */
                int isTomb = !isAcc2 && at2 == MP_PROTO_SLOT;
                if (!isTomb && !(at2 & MP_CONFIGURABLE))
                    m_throw_named(vm, "TypeError",
                                  "Cannot delete property '%s' of function "
                                  "%s", m_str_utf8dup(name),
                                  m_str_utf8dup(m_value_string(obj)));
            }
            m_object_delete(p->props, k2);
        }
        /* the intrinsic length/name are spec-configurable — a
         * spec delete plants a hidden tombstone (MP_PROTO_SLOT, undefined
         * value) so the synthesis reports the property absent forever
         * (spec OrdinaryDelete; node-true) */
        if (name_is(name, "length") || name_is(name, "name")) {
            FnProp* q = p ? p : m_fnprops_attach(vm, m_as_fn(obj));
            if (!q->props) q->props = m_object_new();
            m_object_set(q->props, m_ptr_value(name), M_UNDEFINED);
            m_object_set_attrs(q->props, m_ptr_value(name), MP_PROTO_SLOT);
        }
        return M_TRUE;
    }
    if (m_is_arr(obj)) {
        if (name_is(name, "length"))
            m_throw_named(vm, "TypeError",
                          "Cannot delete property 'length' (strict mode)");
        uint32_t idx;
        if (m_key_to_index(m_ptr_value(name), &idx)) {
            MArray* a = m_as_arr(obj);
            if (a->idxAttrs) { /* a descriptor's configurability :
                node's strict face, probe-pinned */
                char ib[16];
                snprintf(ib, sizeof ib, "%u", idx);
                MValue kv = m_ptr_value(m_string_ascii(ib));
                int isAcc;
                uint8_t at = m_object_own_attrs(a->idxAttrs, kv, &isAcc);
                if ((m_object_find(a->idxAttrs, kv) || isAcc) &&
                    !(at & MP_CONFIGURABLE))
                    m_throw_named(vm, "TypeError",
                                  "Cannot delete property '%s' of "
                                  "[object Array]", ib);
            }
            m_array_set(a, idx, M_UNDEFINED);
            return M_TRUE;
        }
        if (array_named_delete(vm, m_as_arr(obj), m_ptr_value(name),
                               m_str_utf8dup(name)))
            return M_TRUE;
        return M_TRUE; /* nothing own to delete */
    }
    if (m_is_promise(obj)) {
        MPromise* p = m_as_promise(obj);
        if (p->named)
            carrier_named_delete(vm, obj, m_ptr_value(name),
                                 m_str_utf8dup(name), "#<Promise>");
        return M_TRUE;
    }
    if (m_is_typedarray(obj)) {
        MTypedArray* t = m_as_typedarray(obj);
        double n;
        if (m_is_canonical_numeric(m_ptr_value(name), &n)) {
            double ix = trunc(n);
            if (n == ix && !signbit(n) && ix < (double)t->length)
                m_throw_named(vm, "TypeError",
                              "Cannot delete property '%u' of [object %s]",
                              (uint32_t)ix, m_ta_kind_name(t->elemKind));
            return M_TRUE; /* oob / non-integral canonical: nothing own */
        }
        if (t->named)
            carrier_named_delete(vm, obj, m_ptr_value(name),
                                 m_str_utf8dup(name), "#<TypedArray>");
        return M_TRUE;
    }
    if (m_is_arraybuffer(obj)) {
        /* DataView/ArrayBuffer: every key is a named key */
        if (m_as_arraybuffer(obj)->named)
            carrier_named_delete(vm, obj, m_ptr_value(name),
                                 m_str_utf8dup(name), "#<ArrayBuffer>");
        return M_TRUE;
    }
    if (m_is_dataview(obj)) {
        if (m_as_dataview(obj)->named)
            carrier_named_delete(vm, obj, m_ptr_value(name),
                                 m_str_utf8dup(name), "#<DataView>");
        return M_TRUE;
    }
    if (m_is_string(obj) && name_is(name, "length"))
        return M_FALSE; /* non-configurable, per spec */
    if (m_is_set(obj) || m_is_map(obj))
        m_throw_named(vm, "TypeError",
                      "Cannot create properties on a Set/Map (Mikro profile)");
    if (obj == M_UNDEFINED || obj == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    return M_TRUE; /* primitives: nothing own to delete */
}

/* — the symbol-keyed property tier —
 *
 * Own data props (and accessor pairs) keyed by Symbol identity, V8-parity
 * texts probed against node: reads/writes of symbol keys on absent
 * receivers render 'Symbol(desc)', frozen/prevented additions share the
 * "Cannot add property" text, and the well-known faces (Symbol.iterator
 * on Array.prototype et al.) belong to the excluded iterator-protocol
 * tier — symbol reads never resolve them, documented in the profile. */
char* symbol_render(MValue key) {
    return m_str_utf8dup(m_value_string(key)); /* "Symbol(desc)" */
}

/* the family methods tables of the non-object carriers: the
 * @@iterator faces live on the same proto tables the string-keyed
 * method reads use; cached once per boot (leaked at boot by design) */
MObject* family_methods_proto(VM* vm, const char* globalName) {
    int gi = host_global_index(globalName);
    MValue gv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
    if (!m_is_fn(gv)) return NULL;
    FnProp* fp = fnprops_find(m_as_fn(gv));
    return fp ? fp->proto : NULL;
}


/* — the shared iterator drive —
 * The spread-shaped consumers (call/array spreads, Array.from, the
 * container ctors and the Promise combinators) all funnel through
 * this collect: the boot @@iterator symbol (cached once at boot),
 * the GetMethod+call, and the next() loop with for-of's exact
 * refusal texts. The caller owns absorb-vs-throw policy: this drive
 * throws raw, so the consumers that must reject (combinators) wrap
 * the calls through their absorbing machinery. */
/* mikro's value-tag soup for "is this value an Object" — the same
 * shape object.c's it_is_object_like carries (obj/arr/set/map/fn/
 * buffer/typedarray/arraybuffer/dataview/promise). Kept local: the
 * two files already duplicate the family-tag soup idiom (iter_is_*). */
int value_is_object_like(MValue v) {
    return m_is_obj(v) || m_is_arr(v) || m_is_set(v) || m_is_map(v) ||
           m_is_fn(v) || m_is_typedarray(v) || m_is_buffer(v) ||
           m_is_arraybuffer(v) || m_is_dataview(v) || m_is_promise(v);
}
/* the @@asyncIterator boot symbol: the same resolution
 * shape, a second static identity — used by the for-await boot and the
 * async-delegate guard alike */
MValue async_iter_symbol(VM* vm) {
    static MValue aiSym = M_UNDEFINED; /* static: the per-boot identity */
    if (aiSym == M_UNDEFINED) {
        int gi = host_global_index("Symbol");
        MValue sv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
        if (m_is_fn(sv)) {
            FnProp* fp = fnprops_find(m_as_fn(sv));
            if (fp && fp->props)
                aiSym = m_object_get(fp->props,
                            m_ptr_value(m_string_ascii("asyncIterator")));
        }
    }
    return aiSym;
}

/* well-known symbol identities, resolved once per boot (names ride the
 * match/search/replace/split family and friends) */
MValue sym_boot_symbol(VM* vm, const char* name) {
    static MValue cache[16];
    static const char* kCache[16];
    static uint32_t n = 0;
    for (uint32_t i = 0; i < n; i++)
        if (strcmp(kCache[i], name) == 0 && cache[i] != M_UNDEFINED)
            return cache[i]; /* M_UNDEFINED retries: the boot-time resolution
                                can race the global install */
    MValue sym = M_UNDEFINED;
    int gi = host_global_index("Symbol");
    MValue sv = gi >= 0 ? vm->globals[gi] : M_UNDEFINED;
    if (m_is_fn(sv)) {
        FnProp* fp = fnprops_find(m_as_fn(sv));
        if (fp && fp->props)
            sym = m_object_get(fp->props,
                        m_ptr_value(m_string_new(name, (uint32_t)strlen(name))));
    }
    if (n < 16) { kCache[n] = name; cache[n] = sym; n++; }
    return sym;
}

MValue iter_boot_symbol(VM* vm) {
    static MValue iterSym = M_UNDEFINED; /* static: the per-boot identity */
    if (iterSym == M_UNDEFINED) {
        int gi = host_global_index("Symbol");
        MValue sv = gi >= 0 ? vm->globals[gi] : M_UNDEFINED;
        if (m_is_fn(sv)) {
            FnProp* fp = fnprops_find(m_as_fn(sv));
            if (fp && fp->props)
                iterSym = m_object_get(fp->props,
                            m_ptr_value(m_string_ascii("iterator")));
        }
    }
    return iterSym;
}

/* collect coll's iteration into dst (order preserved); throws for-of's
 * texts on foreign shapes; a next() thrown error propagates raw —
 * the caller decides what rejection means for its surface */
/* the tail of iter_collect — the next()/{value, done} walk, shared by
 * iter_collect (the @@iterator path) and the set-op natives (the
 * Set-like record's keys() invocation) */
void iter_drain(VM* vm, MValue it, MArray* dst) {
    /* the IteratorRecord caches NextMethod at creation (spec 7.4.1 /
     * CreateIteratorRecord): the Get happens once — node's observable
     * sequence (getting next … then calling next) pins it */
    MValue nextFn = get_prop_key(vm, it,
                                 m_ptr_value(m_key_ascii("next")));
    if (!m_is_fn(nextFn))
        m_throw_named(vm, "TypeError",
                      "Iterator next is not callable (Mikro profile text)");
    for (;;) {
        MValue res = m_call_value(vm, nextFn, it, NULL, 0);
        if (!value_is_object_like(res))
            m_throw_named(vm, "TypeError",
                          "Iterator result %s is not an object",
                          m_str_utf8dup(m_inspect(vm, res)));
        if (m_truthy(get_prop_key(
                vm, res, m_ptr_value(m_key_ascii("done")))))
            return;
        m_array_set(dst, dst->len, get_prop_key(
            vm, res, m_ptr_value(m_key_ascii("value"))));
    }
}

void iter_collect(VM* vm, MValue coll, MArray* dst) {
    MValue iterSym = iter_boot_symbol(vm);
    MValue method = (m_is_obj(coll) || m_is_arr(coll) || m_is_set(coll) ||
                     m_is_map(coll) || m_is_string(coll) || m_is_fn(coll) ||
                     m_is_typedarray(coll))
        ? get_prop_key(vm, coll, iterSym)
        : M_UNDEFINED;
    if (!m_is_fn(method))
        m_throw_named(vm, "TypeError", "%s is not iterable",
                      m_str_utf8dup(m_is_obj(coll)
                                        ? m_inspect(vm, coll)
                                        : m_value_string(coll)));
    MValue it = m_call_value(vm, method, coll, NULL, 0);
    if (!value_is_object_like(it))
        m_throw_named(vm, "TypeError",
                      "Result of the Symbol.iterator method is not an object");
    iter_drain(vm, it, dst);
}

/* 1 when coll carries the @@iterator face at all (Array.from's
 * iterable-vs-array-like fork turns on this). The gate is the spec's
 * GetMethod (IterableToArrayLike's step 1): an @@iterator property
 * that exists but is not callable is a TypeError — silently falling
 * back to the array-like path is the spec violation node refuses
 * (TypedArray(obj), "@@iterator is not callable" — t262's
 * ctors/object-arg battery). A throwing accessor fires and propagates
 * raw, same law. */
int iter_is_iterable(VM* vm, MValue coll) {
    MValue iterSym = iter_boot_symbol(vm);
    if (!m_is_sym(iterSym)) return 0;
    if (!(m_is_obj(coll) || m_is_arr(coll) || m_is_set(coll) ||
          m_is_map(coll) || m_is_string(coll) || m_is_fn(coll) ||
          m_is_typedarray(coll)))
        return 0;
    MValue method = get_prop_key(vm, coll, iterSym);
    if (method == M_UNDEFINED || method == M_NULL) return 0;
    if (!m_is_fn(method))
        m_throw_named(vm, "TypeError",
                      "%s is not iterable (cannot read property "
                      "Symbol(Symbol.iterator))",
                      m_str_utf8dup(m_inspect(vm, coll)));
    return 1;
}


static void symbol_set(VM* vm, MValue obj, MValue key, MValue val,
                       uint8_t forceAttrs) {
    symbol_set_recv(vm, obj, obj, key, val, forceAttrs);
}


static MValue symbol_delete(VM* vm, MValue obj, MValue key) {
    if (m_is_obj(obj)) {
        MObject* ob = m_as_obj(obj);
        if (m_object_find(ob, key) || m_object_find_accessor(ob, key)) {
            /* the descriptor tier: non-configurable own props refuse
             * deletion — the string path's twin, symbol keys included */
            int isAcc;
            uint8_t at = m_object_own_attrs(ob, key, &isAcc);
            if (!(at & MP_CONFIGURABLE)) {
                char* shown = symbol_render(key);
                m_throw_named(vm, "TypeError",
                              "Cannot delete property '%s' of #<Object>",
                              shown);
            }
        }
        m_object_delete(ob, key); /* absent: true, per spec */
        return M_TRUE;
    }
    if (m_is_fn(obj)) {
        FnProp* p = fnprops_find(m_as_fn(obj));
        if (p && p->props) {
            MObject* ob = p->props;
            if (m_object_find(ob, key) || m_object_find_accessor(ob, key)) {
                int isAcc;
                uint8_t at = m_object_own_attrs(ob, key, &isAcc);
                if (!(at & MP_CONFIGURABLE)) {
                    char* shown = symbol_render(key);
                    m_throw_named(vm, "TypeError",
                                  "Cannot delete property '%s' of function "
                                  "#<Object>", shown);
                }
            }
            m_object_delete(ob, key);
            return M_TRUE;
        }
        return M_TRUE;
    }
    if (m_is_promise(obj)) {
        /* the carrier named layer on promise faces */
        carrier_named_delete(vm, obj, key, symbol_render(key), "#<Promise>");
        return M_TRUE;
    }
    if (m_is_typedarray(obj)) {
        /* the named layer deletes (non-configurable refuses) */
        if (m_as_typedarray(obj)->named)
            carrier_named_delete(vm, obj, key, symbol_render(key),
                                 "#<TypedArray>");
        return M_TRUE;
    }
    if (m_is_arraybuffer(obj)) {
        if (m_as_arraybuffer(obj)->named)
            carrier_named_delete(vm, obj, key, symbol_render(key),
                                 "#<ArrayBuffer>");
        return M_TRUE;
    }
    if (m_is_dataview(obj)) {
        if (m_as_dataview(obj)->named)
            carrier_named_delete(vm, obj, key, symbol_render(key),
                                 "#<DataView>");
        return M_TRUE;
    }
    if (m_is_arr(obj)) {
        MArray* aSymArr = m_as_arr(obj);
        if (array_named_delete(vm, aSymArr, key, symbol_render(key)))
            return M_TRUE;
        return M_TRUE;
    }
    if (obj == M_UNDEFINED || obj == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    return M_TRUE;
}

/* the value-keyed protocol front doors: ToPropertyKey first, then the
 * symbol arms or the string-keyed paths unchanged */
void m_vm_set_prop_key(VM* vm, MValue obj, MValue key, MValue val) {
    /* the shared ordinary throwing-set on a property key — the
     * Iterator-prototype setters ride it (their own-record arm) */
    set_prop_key(vm, obj, key, val, 0);
}

MValue get_prop_key(VM* vm, MValue obj, MValue key) {
    if (m_is_sym(key)) return symbol_get(vm, obj, key);
    return get_prop(vm, obj, m_as_string(key));
}

static void set_prop_key(VM* vm, MValue obj, MValue key, MValue val,
                         uint8_t forceAttrs) {
    if (m_is_sym(key)) { symbol_set(vm, obj, key, val, forceAttrs); return; }
    set_prop(vm, obj, m_as_string(key), val, forceAttrs);
}

static MValue delete_prop_key(VM* vm, MValue obj, MValue key) {
    if (m_is_sym(key)) return symbol_delete(vm, obj, key);
    return delete_prop(vm, obj, m_as_string(key));
}

static MValue delete_index_slot(VM* vm, MValue obj, MValue key) {
    if (m_is_sym(key)) return symbol_delete(vm, obj, key);
    if (m_is_arr(obj)) {
        uint32_t i;
        { MValue ck = m_key_to_string(vm, key);
          if (!m_is_sym(ck) && name_is(m_as_string(ck), "length"))
            m_throw_named(vm, "TypeError",
                          "Cannot delete property 'length' (strict mode)");
        }
        MArray* aNamed = m_as_arr(obj);
        if (aNamed->named && !m_key_to_index(key, &i)) {
            MValue nk = m_key_to_string(vm, key);
            if (array_named_delete(vm, m_as_arr(obj), nk,
                                   m_str_utf8dup(m_as_string(nk))))
                return M_TRUE;
        }
        if (m_key_to_index(key, &i)) {
            MArray* a = m_as_arr(obj);
            if (a->idxAttrs) { /* configurability , node's face */
                char ib[16];
                snprintf(ib, sizeof ib, "%u", i);
                MValue kv = m_ptr_value(m_string_ascii(ib));
                int isAcc2;
                uint8_t at2 = m_object_own_attrs(a->idxAttrs, kv, &isAcc2);
                if ((m_object_find(a->idxAttrs, kv) || isAcc2) &&
                    !(at2 & MP_CONFIGURABLE))
                    m_throw_named(vm, "TypeError",
                                  "Cannot delete property '%s' of "
                                  "[object Array]", ib);
                /* the own descriptor/accessor record goes too */
                m_object_delete(a->idxAttrs, kv);
            }
            m_array_set(a, i, M_HOLE); /* spec: a real hole */
            return M_TRUE;
        }
        return M_TRUE;
    }
    return delete_prop_key(vm, obj, m_key_to_string(vm, key));
}

/* — the IteratorClose tier —
 * IteratorClose and AsyncIteratorClose share the quiet-evaluation
 * shape: GetMethod(iterator, "return") never propagates on its own;
 * the pending completion decides who wins. The quiet read mirrors
 * get_prop's walk for the receiver domain spec asserts can appear
 * (plain objects and functions); containers have no own-name space
 * for "return" in mikro's model (array non-index writes throw), so
 * they answer undefined — an out-of-profile, documented cut: instances of
 * Array carrying a user own "return" property are outside the
 * profile. Getters run absorbed (user code must see IteratorClose
 * throw semantics exactly); everything else never throws. */
static MValue quiet_get_method(VM* vm, MValue obj, const char* name, int* abrupt) {
    *abrupt = 0;
    MString* nm = m_string_new(name, (uint32_t)strlen(name));
    if (m_is_obj(obj)) {
        MObject* o = m_as_obj(obj);
        for (int depth = 0; o && depth < 64; o = o->proto, depth++) {
            MAccessor* acc = m_object_find_accessor(o, m_ptr_value(nm));
            if (acc) {
                int threw = 0;
                MValue av;
                if (acc->get == M_UNDEFINED) return M_UNDEFINED;
                av = m_call_absorbing_this0(vm, acc->get, obj, &threw);
                if (threw) { *abrupt = 1; return av; }
                return av;
            }
            MValue* slot = m_object_find(o, m_ptr_value(nm));
            if (slot) return *slot;
        }
        return M_UNDEFINED;
    }
    if (m_is_fn(obj)) {
        FnProp* p = fnprops_find(m_as_fn(obj));
        if (p && p->props) {
            MAccessor* acc = m_object_find_accessor(p->props, m_ptr_value(nm));
            if (acc) {
                int threw = 0;
                MValue av;
                if (acc->get == M_UNDEFINED) return M_UNDEFINED;
                av = m_call_absorbing_this0(vm, acc->get, obj, &threw);
                if (threw) { *abrupt = 1; return av; }
                return av;
            }
            MValue* slot = m_object_find(p->props, m_ptr_value(nm));
            if (slot) return *slot;
        }
        return M_UNDEFINED;
    }
    return M_UNDEFINED; /* / containers: no name space (out-of-profile cut) */
}

/* The shared prelude of both close flavors (sync/async): GetMethod +
 * the Call, all quiet. Returns the inner result (a promise or a plain
 * value), or M_ITER_DONE when there is nothing to settle — either no
 * return() exists, or the whole affair is swallowed (throw completion),
 * or the close itself produced the propagating error (non-throw,
 * already thrown into the frame). */
MValue m_iterator_close(VM* vm, MValue iterV, int isThrow) {
    int abrupt = 0;
    MValue retFn = quiet_get_method(vm, iterV, "return", &abrupt);
    if (abrupt) {
        if (isThrow) return M_ITER_DONE; /* completion stands */
        m_throw(vm, retFn);            /* close's abrupt propagates  */
    }
    if (retFn == M_UNDEFINED || retFn == M_NULL)
        return M_ITER_DONE;              /* no return(): close is a no-op */
    if (!m_is_fn(retFn)) {
        if (isThrow) return M_ITER_DONE;
        const char* ty = m_is_number(retFn) ? "number"
                       : m_is_string(retFn) ? "string"
                       : m_is_bool(retFn) ? "boolean"
                       : m_is_sym(retFn) ? "symbol"
                       : (m_is_obj(retFn) || m_is_arr(retFn) ||
                          m_is_map(retFn) || m_is_set(retFn) ||
                          m_is_fn(retFn) || m_is_typedarray(retFn) ||
                          m_is_buffer(retFn)) ? "object" : "undefined";
        char buf[160];
        snprintf(buf, sizeof buf, "%s %s is not a function", ty,
                 m_str_utf8dup(m_value_string(retFn)));
        m_throw_named(vm, "TypeError", "%s", buf);
    }
    int threw = 0;
    MValue res = m_call_absorbing_this0(vm, retFn, iterV, &threw);
    if (threw) {
        if (isThrow) return M_ITER_DONE; /* completion stands */
        m_throw(vm, res);                /* close's abrupt propagates */
    }
    /* the swallow-whole arm: the close's outcome is discarded — the
     * host must not report it (an unhandled rejection here flips the
     * process exit code) */
    if (isThrow && m_is_promise(res))
        m_promise_mark_handled(vm, m_as_promise(res));
    return res; /* normal completion — the caller resolves Object-ness */
}

/* absorbing twin of m_iterator_close(isThrow=0) (the helper's
 * NormalCompletion close must be collectable — the generator seals
 * itself, then rethrows the close's abrupt; the re-entrant return()
 * sees the executing state, not the completed one) */
MValue m_iterator_close_absorbing(VM* vm, MValue iterV, int* threw) {
    *threw = 0;
    MValue retFn = quiet_get_method(vm, iterV, "return", threw);
    if (*threw) return retFn; /* a throwing getter is the abrupt */
    if (retFn == M_UNDEFINED || retFn == M_NULL)
        return M_ITER_DONE;   /* no return(): close is a no-op */
    if (!m_is_fn(retFn)) {
        MString* shown = m_value_string(retFn);
        char buf[160];
        snprintf(buf, sizeof buf, "%s is not a function",
                 m_str_utf8dup(shown));
        *threw = 1;
        return m_error_value(vm, "TypeError", buf);
    }
    MValue res = m_call_absorbing_this0(vm, retFn, iterV, threw);
    if (*threw) return res;   /* the close's abrupt travels */
    if (m_is_promise(res))
        m_promise_mark_handled(vm, m_as_promise(res));
    return res; /* NormalCompletion — the caller resolves Object-ness */
}

/* A property Get whose exception is captured instead of escaping —
 * the twin of m_call_absorbing_va for plain reads (the Iterator
 * helpers tier needs it: IteratorNext's done/value Gets on a
 * user-supplied next() result are user code and must see the
 * generator's close-on-abrupt laws, not a raw escape). The absorb
 * machinery is the same one the promise lane uses: an ABSORB_BOUNDARY
 * handler + a sentinel frame; a throw inside any nested exec claims
 * the sentinel and rethrows outward into our landing pad. The raw
 * Get must be the last thing between arm and land — no cleanup is
 * legal mid-flight. */
MValue m_get_absorbing(VM* vm, MValue obj, MValue key, int* abrupt) {
    *abrupt = 0;
    int savedTag = vm->absorbTag;
    vm->absorbTag = 0;
    uint32_t sp0 = vm->sp;
    uint32_t boundaryIdx = vm->fcount;
    if (nHandlers >= HANDLERS_MAX)
        m_fatal("too many nested handlers (profile bound)");
    sHandlers[nHandlers++] =
        (MHandler){boundaryIdx, sp0, ABSORB_BOUNDARY};
    if (vm->fcount >= FRAMES_MAX)
        m_fatal("call stack overflow: too deep (profile bound)");
    vm->frames[vm->fcount++] =
        (Frame){0, 0, ABSORB_BOUNDARY, vm->unit, vm->base, vm->fn,
                vm->thisVal, sp0, nHandlers, M_UNDEFINED, sp0, NULL, 0, 0, 0,
                M_UNDEFINED, 0, 0, 0, NULL, NULL};
    MCheckpoint cp;
    cp.next = vm->checkpointHead;
    cp.frameFloor = boundaryIdx;
    vm->checkpointHead = &cp;
    if (m_setjmp(cp.jb) != 0) {
        /* absorbed: the exception rides on the stack (pushed by m_throw
         * after the claim truncated to our handler's frame) */
        MValue av = vm->stack[vm->sp - 1];
        if (vm->fcount > 0) vm->fcount--;  /* the sentinel frame */
        vm->sp = sp0;
        vm->absorbTag = 0;
        vm->absorbRequested = 0;
        vm->checkpointHead = cp.next;
        *abrupt = 1;
        vm->absorbTag = savedTag;
        return av;
    }
    MValue res = get_prop_key(vm, obj, key);
    vm->fcount--;
    nHandlers--; /* the claim handler was armed before the sentinel */
    vm->sp = sp0;
    vm->checkpointHead = cp.next;
    vm->absorbTag = savedTag;
    return res;
}

/* The m_to_number_absorbing twin — the string-hint OrdinaryToPrimitive
 * (ToPropertyKey's coercion) with the same arm: a throwing coercer
 * closes the source iterator in the taking faces, not escapes raw. */
MValue m_to_primitive_absorbing(VM* vm, MValue v, uint8_t hint, int* abrupt) {
    *abrupt = 0;
    volatile MValue vv = v; /* lives across the setjmp reclaim (the setjmp law) */
    int savedTag = vm->absorbTag;
    vm->absorbTag = 0;
    uint32_t sp0 = vm->sp;
    uint32_t boundaryIdx = vm->fcount;
    if (nHandlers >= HANDLERS_MAX)
        m_fatal("too many nested handlers (profile bound)");
    sHandlers[nHandlers++] =
        (MHandler){boundaryIdx, sp0, ABSORB_BOUNDARY};
    if (vm->fcount >= FRAMES_MAX)
        m_fatal("call stack overflow: too deep (profile bound)");
    vm->frames[vm->fcount++] =
        (Frame){0, 0, ABSORB_BOUNDARY, vm->unit, vm->base, vm->fn,
                vm->thisVal, sp0, nHandlers, M_UNDEFINED, sp0, NULL, 0, 0, 0,
                M_UNDEFINED, 0, 0, 0, NULL, NULL};
    MCheckpoint cp;
    cp.next = vm->checkpointHead;
    cp.frameFloor = boundaryIdx;
    vm->checkpointHead = &cp;
    if (m_setjmp(cp.jb) != 0) {
        MValue av = vm->stack[vm->sp - 1];
        if (vm->fcount > 0) vm->fcount--;  /* the sentinel frame */
        vm->sp = sp0;
        vm->absorbTag = 0;
        vm->absorbRequested = 0;
        vm->checkpointHead = cp.next;
        *abrupt = 1;
        vm->absorbTag = savedTag;
        return av;
    }
    MValue res = m_vm_to_primitive(vm, vv, hint);
    vm->fcount--;
    nHandlers--;
    vm->sp = sp0;
    vm->checkpointHead = cp.next;
    vm->absorbTag = savedTag;
    return res;
}

/* The ToNumber twin of m_get_absorbing — the take/drop limit goes
 * through IfAbruptCloseIterator on coercion failure: a Symbol limit
 * (or an object whose valueOf throws) must close the source, not
 * escape raw. */
MValue m_to_number_absorbing(VM* vm, MValue v, int* abrupt) {
    *abrupt = 0;
    int savedTag = vm->absorbTag;
    vm->absorbTag = 0;
    uint32_t sp0 = vm->sp;
    uint32_t boundaryIdx = vm->fcount;
    if (nHandlers >= HANDLERS_MAX)
        m_fatal("too many nested handlers (profile bound)");
    sHandlers[nHandlers++] =
        (MHandler){boundaryIdx, sp0, ABSORB_BOUNDARY};
    if (vm->fcount >= FRAMES_MAX)
        m_fatal("call stack overflow: too deep (profile bound)");
    vm->frames[vm->fcount++] =
        (Frame){0, 0, ABSORB_BOUNDARY, vm->unit, vm->base, vm->fn,
                vm->thisVal, sp0, nHandlers, M_UNDEFINED, sp0, NULL, 0, 0, 0,
                M_UNDEFINED, 0, 0, 0, NULL, NULL};
    MCheckpoint cp;
    cp.next = vm->checkpointHead;
    cp.frameFloor = boundaryIdx;
    vm->checkpointHead = &cp;
    if (m_setjmp(cp.jb) != 0) {
        MValue av = vm->stack[vm->sp - 1];
        if (vm->fcount > 0) vm->fcount--;  /* the sentinel frame */
        vm->sp = sp0;
        vm->absorbTag = 0;
        vm->absorbRequested = 0;
        vm->checkpointHead = cp.next;
        *abrupt = 1;
        vm->absorbTag = savedTag;
        return av;
    }
    MValue res = m_number_value(m_to_number_value(vm, v));
    vm->fcount--;
    nHandlers--;
    vm->sp = sp0;
    vm->checkpointHead = cp.next;
    vm->absorbTag = savedTag;
    return res;
}

/* — execution — */

/* the interpreter core, re-entrant so natives can call back into JS
 * (m_call_value: map/filter/sort/…). Returns when OP_RETURN pops the frame
 * that exec entered with (fcount drops to `fcountBase`).
 *
 * exec_impl_at additionally starts the loop at `startPc` (a resumed
 * coroutine) and may enter by throwing `throwV` into the restored
 * frame — the rejection-resume path, intercepted by the body's own handlers. */
/* exclusion probe for the object-rest pattern: exclude keys are interned
 * by us, so content-compare against the src keys */
static int m_rest_excluded(const MArray* exclude, MValue k) {
    if (!exclude) return 0;
    for (uint32_t ei = 0; ei < exclude->len; ei++) {
        MValue ev = exclude->items[ei];
        if (m_is_sym(ev) || m_is_sym(k)) {
            if (ev == k) return 1;
        } else if (m_is_string(ev)) {
            MString* es = (MString*)m_as_ptr(ev);
            MString* ks = (MString*)m_as_ptr(k);
            if (es->len == ks->len && memcmp(es->units, ks->units,
                    (size_t)es->len * sizeof(uint16_t)) == 0)
                return 1;
        }
    }
    return 0;
}


/* the for-of iterator record: GetIterator reads the
 * NextMethod once and caches it with the iterator (spec §7.4.1/5) —
 * a hidden-key object unreachable from JS, minted at OP_FOR_OPEN's
 * protocol arms; the slot then carries the record instead of the bare
 * iterator. Unwrap is by hidden key (no getter ever runs). */
static MValue m_for_of_record(VM* vm, MValue iterator, MValue nextFn) {
    if (!m_for_of_record_keys_ready) {
        m_for_of_record_keys[0] = m_ptr_value(m_string_new("\x01v", 2));
        m_for_of_record_keys[1] = m_ptr_value(m_string_new("\x01n", 2));
        m_for_of_record_keys_ready = 1;
    }
    MObject* rec = m_object_new();
    m_object_set(rec, m_for_of_record_keys[0], iterator);
    m_object_set(rec, m_for_of_record_keys[1], nextFn);
    (void)vm;
    return m_obj_value(rec);
}
static int m_for_of_record_get(MValue rec, MValue* itOut, MValue* nextOut) {
    if (!m_is_obj(rec)) return 0;
    if (!m_for_of_record_keys_ready) return 0;
    MObject* o = m_as_obj(rec);
    MValue* vp = m_object_find(o, m_for_of_record_keys[0]);
    MValue* np = m_object_find(o, m_for_of_record_keys[1]);
    if (!vp || !np) return 0;
    if (itOut) *itOut = *vp;
    if (nextOut) *nextOut = *np;
    return 1;
}
static MValue m_for_of_mint_next(VM* vm, MValue iterator) {
    /* the GetMethod at GetIterator time — the only .next read the protocol
     * performs; a non-callable NextMethod is the prologue refusal */
    MValue nextFn = get_prop_key(vm, iterator,
                                 m_ptr_value(m_key_ascii("next")));
    if (!m_is_fn(nextFn))
        m_throw_named(vm, "TypeError",
                      "Iterator is not an object with a callable "
                      "next method (Mikro profile text)");
    return m_for_of_record(vm, iterator, nextFn);
}

MValue exec_impl_at(VM* vm, uint32_t frameFloor, uint32_t startPc,
                           int haveThrow, MValue throwV) {
    MCheckpoint cp;
    cp.next = vm->checkpointHead;
    cp.frameFloor = frameFloor;
    vm->checkpointHead = &cp;

    uint32_t pc = startPc - 1; /* loop's pc++ starts at startPc */
    if (m_setjmp(cp.jb) != 0) {
        /* nonlocal exit via m_throw. vm->unit/base/fn/thisVal/sp/fcount are already
         * restored to the claimed handler's frame. Claim rules:
         * - the outermost exec claims anything: it is the top of the
         * interpreter stack, so resuming there always terminates cleanly;
         * - a nested exec claims only handlers in frames it pushed (its
         * own callbacks/eval), else the abandoned native would resume
         * on garbage — rethrow outward instead.
         * The claimed checkpoint is consumed by the throw; it must be
         * re-armed here (the catch code may throw again), not merely
         * detached, or the next throw finds an empty chain. */
        for (;;) {
            vm->checkpointHead = cp.next; /* detach the consumed node */
            if (vm->asyncReturnPending) {
                /* the throw was converted into a rejected-promise return
                 * (m_throw's async arm). If the converting async frame was
                 * this exec's boundary frame, its caller is C: hand the
                 * promise back — resuming `retPc` (CALL_BOUNDARY) as an
                 * instruction index crashed — a rejected promise
                 * cannot be resumed as an instruction. */
                if (vm->resumeFrame == cp.frameFloor) {
                    MValue ap = vm->stack[vm->sp - 1];
                    vm->asyncReturnPending = 0;
                    vm->checkpointHead = cp.next;
                    return ap;
                }
                if (vm->resumeFrame - 1 >= cp.frameFloor)
                    vm->asyncReturnPending = 0; /* this exec claims below */
                /* else: an outer exec owns the transaction; flag travels */
            }
            if (vm->absorbRequested &&
                vm->resumeFrame - 1 == cp.frameFloor) {
                /* the absorb boundary armed by this exec claimed the
                 * exception: hand it back to the C caller as a value
                 * instead of resuming code. The env must be restored
                 * from the sentinel frame, exactly like OP_RETURN —
                 * otherwise the dead unit leaks into the caller. */
                Frame* sf = &vm->frames[vm->fcount - 1]; /* absorb sentinel */
                MValue av = vm->stack[vm->sp - 1];       /* pushed by m_throw */
                close_upvalues(vm, vm->base);
                vm->unit = sf->retUnit;
                vm->base = sf->retBase;
                vm->fn = sf->retFn;
                vm->thisVal = sf->retThis;
                if (vm->fcount > 0) vm->fcount--;        /* the absorb frame */
                vm->absorbTag = 1;
                vm->absorbRequested = 0;
                vm->checkpointHead = cp.next;
                return av;
            }
            if (vm->absorbRequested) {
                /* armed by an outer exec: not ours to absorb — rethrow
                 * outward so the outer landing handles it */
                m_longjmp(cp.next->jb, 1);
            }
            if (vm->resumeFrame - 1 >= cp.frameFloor) {
                if (m_setjmp(cp.jb) == 0) { /* re-arm for the next throw */
                    vm->checkpointHead = &cp;
                    pc = vm->resumePc - 1; /* loop's pc++ pre-increments */
                    goto interpreter_loop;
                }
                continue; /* threw again instantly: rerun the test */
            }
            m_longjmp(cp.next->jb, 1); /* not ours: rethrow outward */
        }
    }
    if (haveThrow)
        m_throw(vm, throwV); /* resumed rejection: throws at the await site;
                                the body's own handlers catch via the landing */

interpreter_loop:
    for (;;) {
        pc++;
        Instr in = vm->unit->code[pc];
        switch (in.op) {
            case OP_CONST:
                push(vm, vm->unit->pool[in.a]);
                break;

            case OP_GET_GLOBAL:
                if (in.a >= vm->nGlobals)
                    m_fatal("corrupt bytecode: global index out of range");
                push(vm, vm->globals[in.a]);
                break;

            case OP_CALL: {
                if (vm->sp < in.a + 1) m_fatal("stack underflow in call");
                MValue callee = vm->stack[vm->sp - in.a - 1];
                if (!m_is_fn(callee)) {
                    MString* shown = m_value_string(callee);
                    m_errpos_note("call", pc, vm->fn);
                    m_throw_named(vm, "TypeError", "%s is not a function",
                              m_str_utf8dup(shown));
                }
                uint32_t argc = in.a;
                MValue thisArg;
                MFn* fn = bound_unwrap(vm, m_as_fn(callee), &argc, &thisArg);
                uint32_t calleeSlot = vm->sp - argc - 1;
                if (is_native_call(fn)) {
                    MValue res = call_native(vm, fn, thisArg, argc, calleeSlot + 1);
                    vm->sp = calleeSlot;
                    push(vm, res);
                    break;
                }
                if (call_function(vm, fn, argc, calleeSlot + 1, pc + 1, calleeSlot,
                             thisArg, 0, NULL))
                    pc = (uint32_t)-1; /* loop's pc++ starts the callee at 0 */
                break;
            }

            case OP_INVOKE: {
                /* stack: [obj, fn, args...] — this comes from under the callee */
                if (vm->sp < in.a + 2) m_fatal("stack underflow in method call");
                MValue callee = vm->stack[vm->sp - in.a - 1];
                if (!m_is_fn(callee)) {
                    MString* shown = m_value_string(callee);
                    m_errpos_note("call", pc, vm->fn);
                    m_throw_named(vm, "TypeError", "%s is not a function",
                              m_str_utf8dup(shown));
                }
                uint32_t argc = in.a;
                MValue thisArg;
                MFn* fn = bound_unwrap(vm, m_as_fn(callee), &argc, &thisArg);
                uint32_t calleeSlot = vm->sp - argc - 1;
                uint32_t thisSlot = calleeSlot - 1;
                MValue thisv = m_as_fn(callee)->boundTarget ? thisArg
                                                              : vm->stack[thisSlot];
                if (is_native_call(fn)) {
                    MValue res = call_native(vm, fn, thisv, argc, calleeSlot + 1);
                    vm->sp = thisSlot;
                    push(vm, res);
                    break;
                }
                if (call_function(vm, fn, argc, calleeSlot + 1, pc + 1, thisSlot, thisv, 0, NULL))
                    pc = (uint32_t)-1;
                break;
            }

            case OP_CALL_SPREAD: {
                /* [callee, fixed..., spreadArr] — expand, then call */
                if (vm->sp < in.a + 2) m_fatal("stack underflow in spread call");
                uint32_t argc = expand_spread(vm, in.a, in.b);
                MValue callee = vm->stack[vm->sp - argc - 1];
                if (!m_is_fn(callee)) {
                    MString* shown = m_value_string(callee);
                    m_errpos_note("call", pc, vm->fn);
                    m_throw_named(vm, "TypeError", "%s is not a function",
                              m_str_utf8dup(shown));
                }
                MValue thisArg;
                MFn* fn = bound_unwrap(vm, m_as_fn(callee), &argc, &thisArg);
                uint32_t calleeSlot = vm->sp - argc - 1;
                if (is_native_call(fn)) {
                    MValue res = call_native(vm, fn, thisArg, argc, calleeSlot + 1);
                    vm->sp = calleeSlot;
                    push(vm, res);
                    break;
                }
                if (call_function(vm, fn, argc, calleeSlot + 1, pc + 1,
                                  calleeSlot, thisArg, 0, NULL))
                    pc = (uint32_t)-1;
                break;
            }

            case OP_INVOKE_SPREAD: {
                /* [obj, fn, fixed..., spreadArr] with this = obj */
                if (vm->sp < in.a + 3) m_fatal("stack underflow in spread invoke");
                uint32_t argc = expand_spread(vm, in.a, in.b);
                MValue callee = vm->stack[vm->sp - argc - 1];
                if (!m_is_fn(callee)) {
                    MString* shown = m_value_string(callee);
                    m_errpos_note("call", pc, vm->fn);
                    m_throw_named(vm, "TypeError", "%s is not a function",
                              m_str_utf8dup(shown));
                }
                MValue thisArg;
                MFn* fn = bound_unwrap(vm, m_as_fn(callee), &argc, &thisArg);
                uint32_t calleeSlot = vm->sp - argc - 1;
                uint32_t thisSlot = calleeSlot - 1;
                MValue thisv = thisArg != M_UNDEFINED ? thisArg : vm->stack[thisSlot];
                if (m_as_fn(callee)->boundTarget) thisv = thisArg;
                if (is_native_call(fn)) {
                    MValue res = call_native(vm, fn, thisv, argc, calleeSlot + 1);
                    vm->sp = thisSlot;
                    push(vm, res);
                    break;
                }
                if (call_function(vm, fn, argc, calleeSlot + 1, pc + 1,
                                  thisSlot, thisv, 0, NULL))
                    pc = (uint32_t)-1;
                break;
            }

            case OP_SPILL_BASE: {
                /* a parenthesized member reference (spec Reference
                 * transparency): copy the receiver to vm->refBase,
                 * remembering its index, and leave the operand stack
                 * alone; the reader consumes it as usual. The
                 * enclosing ')' either undoes the spill with
                 * OP_INSERT_REF or drops it silently */
                if (in.a == 0) {
                    if (vm->sp == 0) m_fatal("stack underflow in spill-base");
                    vm->refBase = vm->stack[vm->sp - 1];
                    vm->refDepth = vm->sp - 1;
                } else {
                    if (vm->sp < 2) m_fatal("stack underflow in spill-base");
                    vm->refBase = vm->stack[vm->sp - 2];
                    vm->refDepth = vm->sp - 2;
                }
                break;
            }

            case OP_SUPER_BASE: {
                /* spec [[ResolveSuperBase]]: the running closure's
                 * [[HomeObject]]'s [[GetPrototypeOf]] — the lookup
                 * base of a super reference. Homes are: the methods
                 * object (instance members, ctors, instance field
                 * initializers via the ctor frame), the class ctor
                 * (static members), or the object literal itself
                 * (literal members/accessors). */
                MValue homev = vm->fn ? vm->fn->home : M_UNDEFINED;
                if (homev == M_UNDEFINED)
                    /* the compiler's superHome check keeps super
                     * out of homeless units; reaching here means
                     * profile corruption — refuse loudly */
                    m_throw_named(vm, "ReferenceError",
                                  "Unsupported reference to 'super'");
                push(vm, m_next_proto_value(vm, homev));
                break;
            }

            case OP_SUPER_GET: {
                /* [this, base] -> [value] (mode 0) or [this, value]
                 * (mode 1: keep the receiver for a following call/tag).
                 * The property read fires accessors with receiver =
                 * this (spec GetValue through a super reference). */
                MString* name = m_as_string(vm->unit->pool[in.a]);
                MValue base = pop(vm);
                MValue receiver = vm->stack[vm->sp - 1];
                MValue v = get_prop_recv(vm, receiver, base, name);
                if (!in.b) vm->sp--; /* drop the receiver */
                push(vm, v);
                break;
            }

            case OP_SUPER_SET: {
                /* [this, base, value] -> [value] */
                MString* name = m_as_string(vm->unit->pool[in.a]);
                MValue val = pop(vm);
                MValue base = pop(vm);
                MValue receiver = pop(vm);
                super_set_prop(vm, receiver, base, name, val, 0);
                push(vm, val);
                break;
            }

            case OP_SUPER_INDEX_GET: {
                /* [this, base, key] -> [value] (mode 0),
                 * [this, value] (mode 1),
                 * [this, base, key, value] (mode 2: peek,
                 * for the compound-assignment arm which
                 * re-reads the operands afterwards) */
                if (in.b == 2) {
                    MValue key = vm->stack[vm->sp - 1];
                    MValue base = vm->stack[vm->sp - 2];
                    MValue receiver = vm->stack[vm->sp - 3];
                    push(vm, get_index_recv(vm, receiver, base, key));
                    break;
                }
                MValue key = pop(vm);
                MValue base = pop(vm);
                MValue receiver = vm->stack[vm->sp - 1];
                MValue v = get_index_recv(vm, receiver, base, key);
                if (!in.b) vm->sp--; /* drop the receiver */
                push(vm, v);
                break;
            }

            case OP_SUPER_INDEX_SET: {
                /* [this, base, key, value] -> [value] */
                MValue val = pop(vm);
                MValue key = pop(vm);
                MValue base = pop(vm);
                MValue receiver = pop(vm);
                if (m_is_sym(key))
                    symbol_set_recv(vm, receiver, base, key, val, 0);
                else
                    super_set_prop(vm, receiver, base,
                                   m_as_string(m_key_to_string(vm, key)),
                                   val, 0);
                push(vm, val);
                break;
            }

            case OP_SUPER_INC: {
                /* postfix: the old value is ToNumber(old), per spec */
                MString* name = m_as_string(vm->unit->pool[in.a]);
                MValue base = pop(vm);
                MValue receiver = pop(vm);
                MValue oldv = get_prop_recv(vm, receiver, base, name);
                double d = m_to_number_value(vm, oldv) + (in.b ? -1.0 : 1.0);
                super_set_prop(vm, receiver, base, name, m_number_value(d), 0);
                push(vm, m_number_value(m_to_number_value(vm, oldv)));
                break;
            }

            case OP_SUPER_INC_NEW: {
                MString* name = m_as_string(vm->unit->pool[in.a]);
                MValue base = pop(vm);
                MValue receiver = pop(vm);
                MValue oldv = get_prop_recv(vm, receiver, base, name);
                double d = m_to_number_value(vm, oldv) + (in.b ? -1.0 : 1.0);
                super_set_prop(vm, receiver, base, name, m_number_value(d), 0);
                push(vm, m_number_value(d));
                break;
            }

            case OP_SUPER_INDEX_INC: {
                MValue key = pop(vm);
                MValue base = pop(vm);
                MValue receiver = pop(vm);
                MValue oldv = get_index_recv(vm, receiver, base, key);
                double d = m_to_number_value(vm, oldv) + (in.b ? -1.0 : 1.0);
                if (m_is_sym(key))
                    symbol_set_recv(vm, receiver, base, key,
                                    m_number_value(d), 0);
                else
                    super_set_prop(vm, receiver, base,
                                   m_as_string(m_key_to_string(vm, key)),
                                   m_number_value(d), 0);
                push(vm, m_number_value(m_to_number_value(vm, oldv)));
                break;
            }

            case OP_SUPER_INDEX_INC_NEW: {
                MValue key = pop(vm);
                MValue base = pop(vm);
                MValue receiver = pop(vm);
                MValue oldv = get_index_recv(vm, receiver, base, key);
                double d = m_to_number_value(vm, oldv) + (in.b ? -1.0 : 1.0);
                if (m_is_sym(key))
                    symbol_set_recv(vm, receiver, base, key,
                                    m_number_value(d), 0);
                else
                    super_set_prop(vm, receiver, base,
                                   m_as_string(m_key_to_string(vm, key)),
                                   m_number_value(d), 0);
                push(vm, m_number_value(d));
                break;
            }

            case OP_THROW_REF_SUPER:
                m_throw_named(vm, "ReferenceError",
                              "Unsupported reference to 'super'");
                break;

            case OP_BIND_HOME: {
                /* TOS is a closure minted for a class member (or the
                 * static interleave): set its [[HomeObject]] to the
                 * frame-local's value. TOS stays put. */
                MValue cl = peek(vm, 0);
                MValue homev = local(vm, in.a);
                if (m_is_fn(cl) &&
                    (m_is_obj(homev) || m_is_fn(homev)))
                    m_as_fn(cl)->home = homev;
                break;
            }

            case OP_MINT_BRAND: {
                /* a = pool base of number MValues (the declaration-site
                 * private ids of this class evaluation), b = count.
                 * Mint a fresh BrandNode for this evaluation and park
                 * it on the current frame; every closure minted until
                 * OP_END_BRAND binds it (see OP_CLOSURE). */
                uint32_t n = in.b;
                if (in.a + n > vm->unit->poolCount)
                    m_fatal("corrupt brand mint (pool range)");
                BrandNode* node = malloc(sizeof(BrandNode) +
                                         (size_t)n * 2 * sizeof(uint32_t));
                if (!node) m_fatal("out of memory");
                Frame* curF = &vm->frames[vm->fcount - 1];
                node->parent = curF->pendingBrand
                    ? curF->pendingBrand
                    : (vm->fn ? vm->fn->brands : NULL);
                node->count = n;
                for (uint32_t i = 0; i < n; i++) {
                    MValue pidV = vm->unit->pool[in.a + i];
                    if (!m_is_number(pidV))
                        m_fatal("corrupt brand mint (pid operand)");
                    node->declPids[2 * i] =
                        (uint32_t)m_to_number_value(vm, pidV);
                    node->declPids[2 * i + 1] = vm->privBrandCounter++;
                }
                curF->pendingBrand = node;
                break;
            }

            case OP_END_BRAND: {
                /* close the innermost mint scope: restore the frame's
                 * pendingBrand to this node's parent (the enclosing
                 * evaluation's scope, or null at the outermost) */
                Frame* curF = &vm->frames[vm->fcount - 1];
                if (!curF->pendingBrand)
                    m_fatal("corrupt brand mint (END without MINT)");
                curF->pendingBrand = curF->pendingBrand->parent;
                break;
            }

            case OP_INSERT_REF: {
                /* restore [receiver, callee] at the enclosing ')':
                 * shift the stack above vm->refDepth right by one and
                 * install the spilled receiver there. A chain end pad
                 * executed by the nullish path pins refDepth to the
                 * callee slot and refBase to M_UNDEFINED — installing
                 * the sentinel receiver uniformly, no special case */
                if (vm->refDepth > vm->sp)
                    m_fatal("corrupt bytecode: INSERT_REF out of range");
                memmove(&vm->stack[vm->refDepth + 1],
                        &vm->stack[vm->refDepth],
                        (size_t)(vm->sp - vm->refDepth) * sizeof(MValue));
                vm->stack[vm->refDepth] = vm->refBase;
                vm->sp++;
                vm->refBase = M_UNDEFINED;
                break;
            }

            case OP_STASH_KEY: {
                /* a = pool name holding a string MValue: the property
                 * key of a dot-member terminal spilled for an
                 * enclosing parens — kept for OP_DELETE_REF */
                vm->refKey = vm->unit->pool[in.a];
                break;
            }

            case OP_STASH_KEY_STACK: {
                /* the key rides the operand stack (bracket members):
                 * copy TOS without consuming it */
                if (vm->sp == 0) m_fatal("stack underflow in stash-key");
                vm->refKey = vm->stack[vm->sp - 1];
                break;
            }

            case OP_CLEAR_REF: {
                /* the optional-chain nullish path disarms the pending
                 * reference spill. The stack holds exactly the chain's
                 * undefined at [sp-1] — pin refDepth there with a
                 * sentinel refBase, so OP_INSERT_REF needs no special
                 * case at all: the enclosing parens installs [M_UNDEFINED,
                 * callee] and the call layer does the rest (a non-optional
                 * call throws, an optional `?.()` sees nullish and skips) */
                vm->refBase = M_UNDEFINED;
                vm->refKey = M_UNDEFINED;
                vm->refDepth = vm->sp - 1;
                break;
            }

            case OP_DELETE_REF: {
                /* [operandValue] -> [bool]: consume a parenthesized
                 * member reference spilled under an enclosing `delete`
                 * (spec: delete of a Reference deletes its property).
                 * Pop the evaluated operand — it is discarded, the
                 * spilled reference is deleted instead. The base and
                 * key come from the spill slots; refBase/refKey clear
                 * so a later stale decision can never act on them */
                (void)pop(vm); /* the evaluated operand */
                if (vm->refBase == M_UNDEFINED) {
                    /* the pad: the nullish short-circuit skipped the
                     * spill — the operand was never a Reference —
                     * delete yields true (spec) */
                    vm->refKey = M_UNDEFINED;
                    vm->refDepth = 0;
                    push(vm, M_TRUE);
                    break;
                }
                MValue base = vm->refBase;
                MValue key = vm->refKey;
                vm->refBase = M_UNDEFINED;
                vm->refKey = M_UNDEFINED;
                vm->refDepth = 0;
                push(vm, delete_index_slot(vm, base, key));
                break;
            }

            case OP_MINT_SLOT: {
                /* mid-stream local mint: insert the cell at
                 * the frame's local boundary; the pending operand region
                 * [localCount, sp) shifts up one and sp grows. Open
                 * cells and the reference-spill index relocate with
                 * their cells — the mirror image of OP_DROP_SLOT */
                uint32_t abs = vm->base + in.a;
                if (abs > vm->sp)
                    m_fatal("corrupt bytecode: mint slot out of range");
                if (vm->sp >= STACK_MAX)
                    m_fatal("stack overflow (locals + temporaries)");
                if (vm->sp > abs)
                    memmove(&vm->stack[abs + 1], &vm->stack[abs],
                            (size_t)(vm->sp - abs) * sizeof(MValue));
                vm->stack[abs] = M_UNINITIALIZED;
                vm->sp++;
                for (MUpvalue* u = vm->openUpvalues; u; u = u->next)
                    if (u->open && u->abs >= abs) u->abs++;
                if (vm->refDepth != UINT32_MAX && vm->refDepth >= abs)
                    vm->refDepth++;
                break;
            }

            case OP_DROP_SLOT: {
                /* remove stack slot base+a: shift everything above down one.
                 * Open cells pointing above the dropped slot relocate
                 * with their values, so captures stay live (no snapshot). */
                uint32_t from = vm->base + in.a;
                if (from >= vm->sp) m_fatal("corrupt bytecode: DROP_SLOT out of range");
                memmove(&vm->stack[from], &vm->stack[from + 1],
                        (size_t)(vm->sp - from - 1) * sizeof(MValue));
                vm->sp--;
                for (MUpvalue* u = vm->openUpvalues; u; u = u->next)
                    if (u->open && u->abs > from) u->abs--;
                break;
            }

            case OP_MAKE_CLASS: {
                /* stack: [ctorClosure, (name, methodClosure)*b] — attach a
                 * shared methods object (the future instances' proto) and
                 * a statics side-object to the constructor value */
                uint32_t pairs = in.b;
                if (vm->sp < 1 + pairs * 2)
                    m_fatal("stack underflow in class literal");
                MValue ctorv = vm->stack[vm->sp - 1 - pairs * 2];
                if (!m_is_fn(ctorv))
                    m_fatal("corrupt bytecode: class constructor missing");
                MFn* ctor = m_as_fn(ctorv);
                MObject* methods = m_object_new();
                /* baseless classes close on the canonical
                 * Object.prototype at mint; an extends-shape's heritage
                 * wiring overwrites this with the base's methods */
                methods->proto = m_object_proto_object();
                /* spec ClassDefinitionEvaluation: the constructor is
                 * minted first (insertion order index 0) — integer-like
                 * members mint alongside it in the enum walk, so the
                 * prototype's own-key order is indices-ascending, then
                 * constructor, then string members in source order */
                /* the constructor's [[HomeObject]] is the
                 * methods object too (spec ClassDefinitionEvaluation) —
                 * super property reads in a base ctor hit Object.prototype,
                 * in a derived ctor the parent's prototype */
                if (fn_homekind(vm, ctor) == 2)
                    ctor->home = m_obj_value(methods);
                m_object_set(methods,
                             m_ptr_value(m_key_ascii("constructor")),
                             m_fn_value(ctor));
                m_object_set_attrs(methods,
                                   m_ptr_value(m_key_ascii("constructor")),
                                   MP_WRITABLE | MP_CONFIGURABLE);
                uint32_t base = vm->sp - pairs * 2;
                for (uint32_t i = 0; i < pairs; i++) {
                    MValue k = vm->stack[base + 2 * i];
                    MValue m = vm->stack[base + 2 * i + 1];
                    if (!m_is_fn(m))
                        m_fatal("corrupt bytecode: bad class method record");
                    /* computed names: ToPropertyKey — the throwing
                     * protocol (a null-proto object key throws out of
                     * the class evaluation); symbol keys keep their
                     * identity (the tier's storage is symbolic) */
                    int symTag = m_is_sym(k);
                    if (!m_is_string(k) && !symTag) {
                        k = m_key_to_string(vm, k);
                        symTag = m_is_sym(k);
                    }
                    m_object_set(methods, k, m);
                    /* spec DefineMethod: non-enumerable, configurable */
                    m_object_set_attrs(methods, k,
                                       MP_WRITABLE | MP_CONFIGURABLE);
                    /* instances' [[HomeObject]] — the methods
                     * object (the future prototype) */
                    if (fn_homekind(vm, m_as_fn(m)) == 2)
                        m_as_fn(m)->home = m_obj_value(methods);
                    /* spec SetFunctionName: a class method's `name` is
                     * the property key; symbols render V8's bracket
                     * form "[<desc>]", bare for the undescribed (V8
                     * truth, probe-verified); malloc'd wire copies (leaked at boot) */
                    if (symTag) {
                        MSymbol* sy = m_as_sym(k);
                        if (sy->desc) {
                            char* nb = malloc(strlen(sy->desc) + 3);
                            if (!nb) m_fatal("out of memory");
                            sprintf(nb, "[%s]", sy->desc);
                            m_as_fn(m)->name = nb;
                        } else {
                            m_as_fn(m)->name = "";
                        }
                    } else {
                        m_as_fn(m)->name = m_str_utf8dup((MString*)m_as_ptr(k));
                    }
                }
                vm->sp = base;
                /* keep ctor; drop the pairs */
                FnProp* p = m_fnprops_attach(vm, ctor);
                p->proto = methods;
                if (!p->props) p->props = m_object_new();
                MString* protName = m_key_ascii("prototype");
                m_object_set(p->props, m_ptr_value(protName), m_obj_value(methods));
                /* the class `prototype` property is non-enumerable on
                 * the constructor (node: Object.keys(C) never lists it,
                 * for-in neither) */
                m_object_set_attrs(p->props, m_ptr_value(protName), 0);
                break;
            }

            case OP_MAKE_CLASS_EXT: {
                /* stack: [superClass, ctor, (name, method)*b] */
                uint32_t pairs = in.b;
                if (vm->sp < 2 + pairs * 2)
                    m_fatal("stack underflow in class literal");
                uint32_t ctorSlot = vm->sp - 1 - pairs * 2;
                uint32_t superSlot = ctorSlot - 1;
                if (superSlot < vm->base)
                    m_fatal("corrupt bytecode: super constructor slot missing");
                MValue superv = vm->stack[superSlot];
                MValue ctorv = vm->stack[ctorSlot];
                if (!m_is_fn(ctorv))
                    m_fatal("corrupt bytecode: class constructor missing");
                if (!m_is_fn(superv) && superv != M_NULL) {
                    MString* shown = m_value_string(superv);
                    m_throw_named(vm, "TypeError",
                                  "Class extends value %s is not a "
                                  "constructor",
                                  m_str_utf8dup(shown));
                }
                /* the extends-builtins species family stays out of
                 * profile loudly (deviation item 28
                 * keeps the Array ctor itself in, species out): this
                 * fence keeps the reject canonical now that Array is a
                 * function value — without it the derived-ctor path
                 * would accept the extends and construct a silent
                 * wrong (plain object, no array face, probe-verified) */
                {
                    int gi = host_global_index("Array");
                    if (gi >= 0 && vm->globals[gi] == superv)
                        m_throw_named(vm, "TypeError",
                                      "class extends Array is not in the "
                                      "Mikro profile");
                }
                if (m_is_fn(superv)) {
                    /* spec IsConstructor: arrows (and the functions
                     * bound out of them) never construct — a class
                     * extending one throws where V8 does (arrows as
                     * heritage evaluate fine, then fail here) */
                    MFn* sf = m_as_fn(superv);
                    if (sf->boundTarget) {
                        MFn* t = sf->boundTarget;
                        if (!(t->idx & MFN_NATIVE) &&
                            vm->root->functions[t->idx].isArrow)
                            m_throw_named(vm, "TypeError",
                                          "Class extends value is not a "
                                          "constructor");
                    } else if (!(sf->idx & MFN_NATIVE) &&
                               vm->root->functions[sf->idx].isArrow) {
                        m_throw_named(vm, "TypeError",
                                      "Class extends value is not a "
                                      "constructor");
                    }
                }
                MFn* ctor = m_as_fn(ctorv);
                MObject* methods = m_object_new();
                /* baseless classes close on the canonical
                 * Object.prototype at mint; the heritage wiring farther
                 * down overwrites this with the base's methods */
                methods->proto = m_object_proto_object();
                /* spec ClassDefinitionEvaluation: the constructor is
                 * minted first (insertion order index 0) — see the
                 * baseless arm's note */
                /* the constructor's [[HomeObject]] is the
                 * methods object too (spec ClassDefinitionEvaluation) —
                 * super property reads in a base ctor hit Object.prototype,
                 * in a derived ctor the parent's prototype */
                if (fn_homekind(vm, ctor) == 2)
                    ctor->home = m_obj_value(methods);
                m_object_set(methods,
                             m_ptr_value(m_key_ascii("constructor")),
                             m_fn_value(ctor));
                m_object_set_attrs(methods,
                                   m_ptr_value(m_key_ascii("constructor")),
                                   MP_WRITABLE | MP_CONFIGURABLE);
                uint32_t base = vm->sp - pairs * 2;
                for (uint32_t i = 0; i < pairs; i++) {
                    MValue k = vm->stack[base + 2 * i];
                    MValue m = vm->stack[base + 2 * i + 1];
                    if (!m_is_fn(m))
                        m_fatal("corrupt bytecode: bad class method record");
                    /* computed names: ToPropertyKey — the throwing
                     * protocol (a null-proto object key throws out of
                     * the class evaluation); symbol keys keep their
                     * identity (the tier's storage is symbolic) */
                    int symTag = m_is_sym(k);
                    if (!m_is_string(k) && !symTag) {
                        k = m_key_to_string(vm, k);
                        symTag = m_is_sym(k);
                    }
                    m_object_set(methods, k, m);
                    /* spec DefineMethod: non-enumerable, configurable */
                    m_object_set_attrs(methods, k,
                                       MP_WRITABLE | MP_CONFIGURABLE);
                    /* instances' [[HomeObject]] — the methods
                     * object (the future prototype) */
                    if (fn_homekind(vm, m_as_fn(m)) == 2)
                        m_as_fn(m)->home = m_obj_value(methods);
                    /* spec SetFunctionName: a class method's `name` is
                     * the property key; symbols render V8's bracket
                     * form "[<desc>]", bare for the undescribed (V8
                     * truth, probe-verified); malloc'd wire copies (leaked at boot) */
                    if (symTag) {
                        MSymbol* sy = m_as_sym(k);
                        if (sy->desc) {
                            char* nb = malloc(strlen(sy->desc) + 3);
                            if (!nb) m_fatal("out of memory");
                            sprintf(nb, "[%s]", sy->desc);
                            m_as_fn(m)->name = nb;
                        } else {
                            m_as_fn(m)->name = "";
                        }
                    } else {
                        m_as_fn(m)->name = m_str_utf8dup((MString*)m_as_ptr(k));
                    }
                }
                /* chain the methods object to the base class's methods, so
                 * `instanceof` walks the whole heritage */
                /* spec ClassDefinitionEvaluation: Get(superclass,
                 * "prototype") must be Object or Null — node's exact
                 * refusal text. One read serves the validity check and
                 * the chain link below */
                MValue protoProp = M_UNDEFINED;
                if (m_is_fn(superv))
                    protoProp = get_prop_key(
                        vm, superv,
                        m_ptr_value(m_key_ascii("prototype")));
                if (m_is_fn(superv) && !m_is_obj(protoProp) &&
                    !m_is_fn(protoProp) && protoProp != M_NULL) {
                    MString* shown = m_value_string(protoProp);
                    m_throw_named(vm, "TypeError",
                                  "Class extends value does not have "
                                  "valid prototype property %s",
                                  m_str_utf8dup(shown));
                }
                MObject* baseMethods = NULL;
                if (m_is_fn(superv)) {
                    FnProp* bp = fnprops_find(m_as_fn(superv));
                    if (bp && bp->proto) {
                        baseMethods = bp->proto;
                    } else if (m_is_obj(protoProp)) {
                        baseMethods = m_as_obj(protoProp);
                    }
                    /* a fn-valued prototype is spec-valid but the flat
                     * model's chains are MObject-typed — the link bottoms
                     * out at Object.prototype (fn-in-chain tier) */
                }
                if (baseMethods) methods->proto = baseMethods;
                else if (superv == M_NULL)
                    /* spec ClassDefinitionEvaluation: a null heritage
                     * chains the prototype object to null — never the
                     * canonical Object.prototype */
                    methods->proto = NULL;
                else if (!methods->proto) {
                    /* a baseless class's methods chain closes on
                     * the canonical Object.prototype (node: getPrototypeOf(
                     * C.prototype) === Object.prototype; instances then
                     * instanceof Object through instance->methods->canon) */
                    methods->proto = m_object_proto_object();
                }
                vm->sp = superSlot;
                push(vm, ctorv); /* the class value stays on the stack */
                FnProp* p = m_fnprops_attach(vm, ctor);
                p->proto = methods;
                p->superClass = superv;
                /* spec ClassDefinitionEvaluation: D.[[Prototype]] === the
                 * superclass value — the fnProto link serves static
                 * inheritance (D's statics walk the chain) and
                 * Object.getPrototypeOf(D) === B; before this the flat
                 * model answered the methods object there */
                /* spec/node: `extends null` classes chain to
                 * %Function.prototype% — null means "no explicit link",
                 * not a literal null hop (node: getPrototypeOf(E) ===
                 * Function.prototype for `class E extends null {}`) */
                p->fnProto = superv == M_NULL ? M_UNDEFINED : superv;
                if (!p->props) p->props = m_object_new();
                MString* protName = m_key_ascii("prototype");
                m_object_set(p->props, m_ptr_value(protName),
                             m_obj_value(methods));
                /* same non-enumerable property law on the extends mint —
                 * keys/for-in never list `prototype` (node) */
                m_object_set_attrs(p->props, m_ptr_value(protName), 0);
                break;
            }

            case OP_NEW: {
                if (vm->sp < in.a + 1) m_fatal("stack underflow in construct");
                uint32_t calleeSlot = vm->sp - in.a - 1;
                MValue callee = vm->stack[calleeSlot];
                if (!m_is_fn(callee)) {
                    MString* shown = m_value_string(callee);
                    m_throw_named(vm, "TypeError",
                                  "%s is not a constructor",
                                  m_str_utf8dup(shown));
                }
                MFn* fn = m_as_fn(callee);
                if (fn->boundTarget) {
                    /* new (f.bind(x, a))(b): construct the target with the
                     * bound args prepended; the bound this is ignored for
                     * constructors (spec [[Construct]]) */
                    MArray* boundArgs = m_is_arr(fn->boundArgs)
                                            ? m_as_arr(fn->boundArgs) : NULL;
                    uint32_t nBound = boundArgs ? (uint32_t)boundArgs->len : 0;
                    if (nBound) {
                        if (vm->sp + nBound > STACK_MAX)
                            m_fatal("stack overflow (locals + temporaries)");
                        memmove(vm->stack + calleeSlot + 1 + nBound,
                                vm->stack + calleeSlot + 1,
                                in.a * sizeof *vm->stack);
                        for (uint32_t i = 0; i < nBound; i++)
                            vm->stack[calleeSlot + 1 + i] = boundArgs->items[i];
                        vm->sp += nBound;
                        in.a = in.a + nBound;
                    }
                    callee = m_fn_value(fn->boundTarget);
                    fn = fn->boundTarget;
                    vm->stack[calleeSlot] = callee;
                }
                if (is_native_call(fn)) {
                    /* spec [[Construct]]-absent natives: the call-only
                     * global fns throw (V8: "isNaN is not a constructor") */
                    if (fn->name && native_is_call_only(fn->name)) {
                        MString* shown = m_value_string(callee);
                        m_throw_named(vm, "TypeError",
                                      "%s is not a constructor",
                                      m_str_utf8dup(shown));
                    }
                    /* the abstract %TypedArray% intrinsic — node: both call forms
                     * throw the same spec text */
                    if (fn->name && strcmp(fn->name, "TypedArray") == 0)
                        m_throw_named(vm, "TypeError",
                                      "Abstract class TypedArray not "
                                      "directly constructable");
                    /* the abstract Iterator —
                     * node: "Abstract class Iterator not directly
                     * constructable" */
                    if (fn->name && strcmp(fn->name, "Iterator") == 0)
                        m_throw_named(vm, "TypeError",
                                      "Abstract class Iterator not "
                                      "directly constructable");
                    /* %Function.prototype% is not a
                     * constructor — node: TypeError from new */
                    if (vm->fnStratumFP && fn == vm->fnStratumFP)
                        m_throw_named(vm, "TypeError",
                                      "Function.prototype is not a "
                                      "constructor");
                    FnProp* p = fnprops_find(fn);
                    /* the [[Construct]] law —
                     * mikro marks its genuine constructors by the
                     * p->proto link planted at boot (the ctor's
                     * prototype object); every other native is call-only
                     * and refuses, exactly as node (V8: "Math.max is not
                     * a constructor") */
                    if (!p || !p->proto) {
                        MString* shown = m_value_string(callee);
                        m_throw_named(vm, "TypeError",
                                      "%s is not a constructor",
                                      m_str_utf8dup(shown));
                    }
                    MObject* fresh = m_object_new();
                    fresh->proto = p->proto;
                    vm->nativeConstruct = 1;
                    MValue res = call_native(vm, fn, m_obj_value(fresh),
                                             in.a, calleeSlot + 1);
                    vm->nativeConstruct = 0;
                    /* [[Construct]] result law:
                     * a constructor whose native returns a non-object
                     * yields the fresh instance (node: new clearTimeout()
                     * is [object Object]) */
                    if (!prim_spec_object(res)) res = m_obj_value(fresh);
                    vm->sp = calleeSlot;
                    push(vm, res);
                    break;
                }
                FnDef* def = &vm->root->functions[fn->idx];
                if (def->isArrow)
                    m_throw_named(vm, "TypeError",
                                  "arrow functions are not constructors");
                if (def->isGenerator)
                    m_throw_named(vm, "TypeError",
                                  "generator functions are not constructors");
                if (def->isAsync)
                    /* spec: async functions carry no [[Construct]]
                     * internal method — node: TypeError from new */
                    m_throw_named(vm, "TypeError",
                                  "async functions are not constructors");
                if (def->isMethod)
                    /* spec: method definitions carry no [[Construct]]
                     * internal method (14.3.8) — node: TypeError from new */
                    m_throw_named(vm, "TypeError",
                                  "methods are not constructors");
                FnProp* p = fnprops_find(fn);
                /* a derived constructor starts uninitialized: super()
                 * creates the instance (new.target = the derived class)
                 * and binds `this` — no up-front instance exists */
                if (p && (m_is_fn(p->superClass) || p->superClass == M_NULL)) {
                    if (call_function(vm, fn, in.a, calleeSlot + 1, pc + 1,
                                      calleeSlot, M_UNINITIALIZED, 1, fn))
                        pc = (uint32_t)-1;
                    break;
                }
                MObject* fresh = m_object_new();
                if (p && p->proto) fresh->proto = p->proto;
                else mint_proto_link(vm, fresh, plain_proto_value(vm, fn));
                if (call_function(vm, fn, in.a, calleeSlot + 1, pc + 1,
                                 calleeSlot, m_obj_value(fresh), 1, fn))
                    pc = (uint32_t)-1;
                break;
            }

            case OP_SUPER_CALL: {
                if (vm->sp < in.a) m_fatal("stack underflow in super call");
                pc = (uint32_t)do_super_call(vm, in.a, pc);
                break;
            }

            case OP_SUPER_CALL_FORWARD: {
                /* the implicit derived constructor: re-push exactly the
                 * frame's actual arguments (not the 64-slot envelope —
                 * padded undefineds are not supplied) and forward them
                 * all to the super constructor */
                uint32_t nd = vm->frames[vm->fcount - 1].argCount;
                if (vm->base + nd > vm->sp)
                    m_fatal("corrupt bytecode: super forward out of frame");
                for (uint32_t i = 0; i < nd; i++)
                    push(vm, vm->stack[vm->base + i]);
                pc = (uint32_t)do_super_call(vm, nd, pc);
                break;
            }

            case OP_INSTANCEOF: {
                MValue r = pop(vm);
                MValue l = pop(vm);
                /* documented divergence interplay: Array is a namespace-
                 * object (typeof "object"), yet `[] instanceof Array`
                 * must be true — the namespace acts as the ctor for this
                 * one shape, keeping both truths */
                int isArrayNs = 0;
                if (!m_is_fn(r)) {
                    int gi = host_global_index("Array");
                    isArrayNs = gi >= 0 && vm->globals[gi] == r;
                    if (!isArrayNs)
                        m_throw_named(vm, "TypeError",
                                      "Right-hand side of 'instanceof' is "
                                      "not callable");
                }
                /* spec InstanceofOperator / OrdinaryHasInstance: the
                 * left-hand side's Type is checked before any Get on
                 * the callee's 'prototype' — `0 instanceof F` yields
                 * false without touching the callee (node probe-verified;
                 * a throwing getter is not called) */
                if (!prim_spec_object(l)) {
                    push(vm, M_FALSE);
                    break;
                }
                int hit = 0;
                {
                    MValue target = M_UNDEFINED;
                    if (m_is_fn(r)) {
                        /* spec: Get(F, "prototype") — the fn's own
                         * property is the truth, fully resolved through
                         * the fn face (own static first, then the class
                         * mint's own prototype object, the stratum's
                         * Function.prototype face, else the default
                         * minted prototype); a fn-typed prototype value
                         * participates too (the marked-slot law) */
                        MValue pval = get_fn_prop_recv(vm, r, m_as_fn(r),
                            m_key_ascii("prototype"));
                        /* spec: Type(P) is not Object -> TypeError with
                         * the callee and the offending value (node's
                         * exact message) — V8 quantifies it for every
                         * primitive shape */
                        if (!m_is_obj(pval) && !m_is_fn(pval))
                            m_throw_named(vm, "TypeError",
                                "Function has non-object prototype '%s' "
                                "in instanceof check",
                                m_str_utf8dup(m_value_string(pval)));
                        target = pval;
                    }
                    if (target != M_UNDEFINED) {
                        /* the unified fn-aware chain walk —
                         * MValue steps so function hops (the stratum)
                         * participate; every [[Prototype]] step on the
                         * instance side is consulted */
                        /* spec OrdinaryHasInstance: the check runs on
                         * the ancestors of V — never on V itself
                         * (`F.prototype instanceof F` is false) */
                        MValue cur = l;
                        for (int depth = 0; depth < 64; depth++) {
                            MValue nx = m_next_proto_value(vm, cur);
                            if (nx == M_NULL || nx == M_UNDEFINED ||
                                nx == cur)
                                break;
                            if (nx == target) {
                                hit = 1;
                                break;
                            }
                            cur = nx;
                        }
                    }
                }
                if (!hit) {
                    /* container instances answer their own ctors (spec):
                     * array/set/map/promise/date/buffer values are not
                     * obj-tagged, so the chain walk cannot see them —
                     * name-match the ctor instead. Primitives (string,
                     * number, boolean, symbol) answer nothing: only
                     * boxed values would — and there is no boxing tier */
                    const char* want = NULL;
                    if (m_is_arr(l)) want = "Array";
                    else if (m_is_set(l))
                        want = m_as_set(l)->weak ? "WeakSet" : "Set";
                    else if (m_is_map(l))
                        want = m_as_map(l)->weak ? "WeakMap" : "Map";
                    else if (m_is_promise(l)) want = "Promise";
                    /* dates are MObjects now: the plain-object arm covers their chains */
                    else if (m_is_buffer(l)) want = "Buffer"; /*   */
                    else if (m_is_arraybuffer(l)) want = "ArrayBuffer";
                    else if (m_is_dataview(l)) want = "DataView";
                    else if (m_is_typedarray(l))
                        want = m_ta_kind_name(m_as_typedarray(l)->elemKind);
                    if (want) {
                        if (isArrayNs) {
                            if (strcmp(want, "Array") == 0) hit = 1;
                        } else {
                            const char* rn = m_fn_name(m_as_fn(r));
                            if (rn && strcmp(rn, want) == 0) hit = 1;
                        }
                        /* the container values close their spec
                         * chains on Object.prototype (instance ->
                         * Kind.prototype -> Object.prototype — everything
                         * is an Object in node; the canonical chain makes
                         * the truth answerable now) */
                        if (!hit && m_is_fn(r)) {
                            FnProp* rfp = fnprops_find(m_as_fn(r));
                            if (rfp && rfp->proto == m_object_proto_object())
                                hit = 1;
                        }
                    }
                    /* functions and the byte kinds chain to the
                     * canonical too (node: f instanceof Object true;
                     * primitives answer nothing — no boxing tier) */
                    if (!hit && (m_is_fn(l) || m_is_buffer(l) ||
                                 m_is_hash(l) || m_is_typedarray(l) ||
                                 m_is_arraybuffer(l) || m_is_dataview(l))) {
                        if (m_is_fn(r)) {
                            FnProp* rfp2 = fnprops_find(m_as_fn(r));
                            if (rfp2 &&
                                rfp2->proto == m_object_proto_object())
                                hit = 1;
                        }
                    }
                    /* the intrinsic itself: every typed array is an
                     * instance of %TypedArray% — the chain is not walkable for t/a
                     * values, name-match the intrinsic singleton */
                    if (!hit && m_is_typedarray(l) && m_is_fn(r) &&
                        sTaIntrinsic != NULL &&
                        m_as_fn(r) == sTaIntrinsic)
                        hit = 1;
                }
                push_bool(vm, hit);
                break;
            }

            case OP_PUSH_HANDLER: {
                if (nHandlers >= HANDLERS_MAX)
                    m_fatal("too many nested handlers (profile bound)");
                sHandlers[nHandlers++] =
                    (MHandler){vm->fcount - 1, vm->sp, in.a};
                break;
            }

            case OP_POP_HANDLER: {
                if (nHandlers == 0)
                    m_fatal("corrupt bytecode: handler underflow");
                nHandlers--;
                break;
            }

            case OP_AWAIT: {
                MValue v = pop(vm);
                /* the IteratorClose tier: OP_AFOR_CLOSE
                 * pushes M_ITER_DONE when there is nothing to await
                 * (no return() / a swallowed throw-completion) — pass
                 * the sentinel straight through to OP_ITER_CLOSE_END */
                if (v == M_ITER_DONE) {
                    push(vm, M_ITER_DONE);
                    break;
                }
                /* spec PromiseResolve first (thenable tier): a
                 * mikro promise rides as-is; an object is checked for a
                 * callable `then` — the property read happens here,
                 * synchronously, under absorb, so a throwing getter
                 * rejects the wrap (IfAbruptRejectPromise; node's split,
                 * probed: the getter fires before any conversion job);
                 * if callable, the `then` call is queued as one
                 * microtask job with the wrap's (resolve, reject). Any
                 * other value (primitives, then-less objects) wraps
                 * into a fresh fulfilled promise. then the frame
                 * suspends on the resulting promise uniformly — every
                 * await costs node's one microtask hop, `await 5`
                 * included. */
                MPromise* target;
                MValue thenFn = M_UNDEFINED;
                int isThenable = 0;
                if (m_is_promise(v)) {
                    /* the full sec-promise-resolve law at the await
                     * site (Get(v, "constructor") under absorb;
                     * SameValue → rides; else the capability lane) —
                     * the PromiseResolve law at the adoption site */
                    target = m_as_promise(m_promise_resolve_value(vm, v));
                } else if (m_is_obj(v)) {
                    int gthrew = 0;
                    MValue tv = m_call_absorbing(vm,
                        m_fn_value(m_native_fn_at(vm,
                            m_registry_offset(MREG_PROMISE_INTERNAL, 5))),
                        v, &gthrew);
                    if (gthrew) {
                        target = m_promise_new();
                        m_promise_mark_handled(vm, target);
                        m_promise_settle(vm, target, 2, tv);
                    } else if (m_is_fn(tv)) {
                        target = m_promise_new();
                        m_promise_mark_handled(vm, target);
                        thenFn = tv;
                        isThenable = 1;
                    } else {
                        target = m_promise_new();
                        m_promise_settle(vm, target, 1, v);
                    }
                } else {
                    target = m_promise_new();
                    m_promise_settle(vm, target, 1, v);
                }
                /* an awaited promise is a handled promise — the value
                 * flows (or the reason throws) at the await site when
                 * the continuation resumes */
                m_promise_mark_handled(vm, target);
                Frame* ff = &vm->frames[vm->fcount - 1];
                if (ff->asyncPromise == M_UNDEFINED && !ff->isEntry)
                    m_throw_named(vm, "Error",
                         "await on an unsettled promise (Mikro profile)");
                if (ff->genNode != M_UNDEFINED &&
                    ff->genFloor == vm->fcount - 1) {
                    /* — an async generator's own await: the
                     * multi-frame capture (the same floor-to-top window
                     * a yield parks), parked on the awaited promise's
                     * reaction. The request promise stays in the body
                     * frame — its asyncPromise is the head request — so
                     * a throw racing this suspension converts to the
                     * request's rejection by the plain async machinery.
                     * The resumed frames re-drive the body inside the
                     * reaction; the next yield/return arm settles. */
                    MGenerator* g = (MGenerator*)m_as_ptr(ff->genNode);
                    MSuspend* s2 = gen_capture(vm, ff->genFloor, pc + 1, 0);
                    if (in.b) s2->swallow = 1; /*  rejection -> sentinel */
                    g->state = M_GEN_AWAITING;
                    m_promise_await_suspend(vm, target, s2);
                    if (isThenable)
                        m_promise_thenable_job(vm, target, thenFn, v);
                    /* the thenable job rides the fork too — the
                     * `yield await {then(res){}}` case must park and
                     * resume through the queue line: the wrap's settle
                     * runs as one queued job */
                    Frame* fl0 = &vm->frames[ff->genFloor];
                    nHandlers = fl0->handlerEntry;
                    vm->fcount = ff->genFloor;
                    vm->unit = fl0->retUnit;
                    vm->base = fl0->retBase;
                    vm->fn = fl0->retFn;
                    vm->thisVal = fl0->retThis;
                    vm->checkpointHead = cp.next;
                    return M_UNDEFINED; /* the runner discards; the
                                           step reads the node state */
                }
                MSuspend* s = suspend_capture(vm, pc + 1);
                if (in.b) s->swallow = 1; /*  rejection -> sentinel */
                if (ff->asyncPromise != M_UNDEFINED) {
                    /* an async body: the caller receives its promise,
                     * exactly like an async return; settling waits for
                     * the resumed body's completion */
                    MValue ap = ff->asyncPromise;
                    ff->asyncPromise = M_UNDEFINED;
                    m_promise_await_suspend(vm, target, s);
                    push(vm, ap);
                } else {
                    /* the entry frame parks. The reaction is
                     * kept as a VM root — an awaited promise nothing
                     * else holds must not be collected while the whole
                     * program waits on it. */
                    vm->topAwaitRoot = m_promise_await_suspend(vm, target, s);
                    vm->progSuspended = 1;
                    push(vm, M_UNDEFINED);
                }
                if (isThenable)
                    m_promise_thenable_job(vm, target, thenFn, v);
                goto return_body; /* the OP_RETURN bookkeeping */
            }

            /* — for await...of — the async consumer's
             * three arms. No fast paths; the step result (promise or
             * plain object) reads through the chain; every suspension
             * rides the emission's OP_AWAIT of the enclosing async
             * frame, never these arms. */

            case OP_AFOR_BOOT: {
                /* a = the $ait slot (currently holding the source value,
                 * stack-aligned); b = the $sync slot. Boot: read
                 * @@asyncIterator through the chain, call it (an async
                 * iterator's next() answers promises; $sync stays 0);
                 * absent -> the spec's sync carriage: @@iterator, with
                 * $sync=1 marking value-awaits. Neither -> node's
                 * TypeError texts (the async tragedy: the object is
                 * iterable, just not consumed by for-await in node either
                 * unless synchronous... per spec: sync fallback is the
                 * carriage). */
                uint32_t srcAbs = vm->base + in.a;
                uint32_t syncAbs = vm->base + in.b;
                if (srcAbs >= vm->sp || syncAbs >= vm->sp)
                    m_fatal("corrupt bytecode: for-await slot out of range");
                MValue src = vm->stack[srcAbs];
                static MValue aiSym = M_UNDEFINED; /* static: per-boot identity */
                if (aiSym == M_UNDEFINED) {
                    int gi = host_global_index("Symbol");
                    MValue sv2 = gi >= 0
                        ? m_vm_global_at(vm, gi) : M_UNDEFINED;
                    if (m_is_fn(sv2)) {
                        FnProp* fp2 = fnprops_find(m_as_fn(sv2));
                        if (fp2 && fp2->props)
                            aiSym = m_object_get(
                                fp2->props,
                                m_ptr_value(m_string_ascii(
                                    "asyncIterator")));
                    }
                }
                MValue method = (m_is_obj(src) || m_is_arr(src) ||
                                 m_is_set(src) || m_is_map(src) ||
                                 m_is_fn(src) || m_is_string(src))
                    ? get_prop_key(vm, src, aiSym)
                    : M_UNDEFINED;
                int isSync = 0;
                if (!m_is_fn(method)) {
                    method = (m_is_obj(src) || m_is_arr(src) ||
                              m_is_set(src) || m_is_map(src) ||
                              m_is_fn(src) || m_is_string(src))
                        ? get_prop_key(vm, src, iter_boot_symbol(vm))
                        : M_UNDEFINED;
                    isSync = 1; /* the sync carriage: values awaited    */
                }
                if (!m_is_fn(method)) {
                    MString* shown = m_is_obj(src)
                                     ? m_inspect(vm, src) : m_value_string(src);
                    m_throw_named(vm, "TypeError",
                                  "%s is not iterable", m_str_utf8dup(shown));
                }
                MValue iter = m_call_value(vm, method, src, NULL, 0);
                if (!m_is_obj(iter) && !m_is_arr(iter) && !m_is_fn(iter) &&
                    !m_is_map(iter) && !m_is_set(iter))
                    m_throw_named(vm, "TypeError",
                                  "Result of the Symbol.iterator method "
                                  "is not an object");
                vm->stack[srcAbs] = iter;   /* $ait = the booted iterator */
                vm->stack[syncAbs] = isSync ? M_TRUE : M_FALSE;
                break;
            }

            case OP_AFOR_WRAP: {
                /* a = $ait (the sync iterator), b = $res. The
                 * AsyncFromSyncIterator wrap: mint the wrap
                 * promise synchronously — the sync next() call, the
                 * continuation's PromiseResolve law and the unwrap
                 * reaction all fire inside; store the wrap promise
                 * into $res (the loop's OP_AWAIT suspends on it) */
                uint32_t resAbs = vm->base + in.b;
                if (resAbs >= vm->sp)
                    m_fatal("corrupt bytecode: for-await res slot");
                MValue iterV = local(vm, in.a);
                vm->stack[resAbs] = m_afor_wrap(vm, iterV);
                break;
            }

            case OP_AFOR_NEXT: {
                /* a = $ait (the async iterator), b = $res. Read next()
                 * and store into the $res local — never a push: the loop
                 * discipline keeps every live value in slots, so the
                 * element bindings stay exactly aligned) */
                uint32_t resAbs = vm->base + in.b;
                if (resAbs >= vm->sp)
                    m_fatal("corrupt bytecode: for-await res slot");
                MValue iterV = local(vm, in.a);
                MValue nextFn = get_prop_key(
                    vm, iterV, m_ptr_value(m_key_ascii("next")));
                if (!m_is_fn(nextFn))
                    m_throw_named(vm, "TypeError",
                                  "The iterator does not have a next "
                                  "method (Mikro profile text)");
                MValue res = m_call_value(vm, nextFn, iterV, NULL, 0);
                vm->stack[resAbs] = res;
                break;
            }

            case OP_AFOR_CLOSE: {
                /* the async IteratorClose tier: identical to
                 * OP_ITER_CLOSE — the shared quiet prelude; the caller
                 * emits OP_AWAIT (swallow for a throw completion,
                 * plain otherwise) then OP_ITER_CLOSE_END. The $ait
                 * slot survives below sp */
                MValue iterV = vm->stack[vm->base + in.a];
                if (iterV == M_UNDEFINED || iterV == M_NULL) {
                    push(vm, M_ITER_DONE);
                    break;
                }
                push(vm, m_iterator_close(vm, iterV, (int)(in.b & 1u)));
                break;
            }

            case OP_ITER_CLOSE_END: {
                /* the async/sync closer's verdict: the await
                 * has run (async) or the result is in hand (sync);
                 * b&1: throw completion — the pending error stands,
                 * the promise (if any) is marked handled and dropped;
                 * b==0: the inner result must be an Object (spec step
                 * 8) — a non-object throws node's TypeError */
                MValue v = pop(vm);
                if (v == M_ITER_DONE) break; /* / nothing to settle */
                if (in.b & 1u) {
                    if (m_is_promise(v)) m_promise_mark_handled(vm, m_as_promise(v));
                    break; /* completion stands */
                }
                if (!value_is_object_like(v))
                    m_throw_named(vm, "TypeError",
                                  "Iterator result %s is not an object",
                                  m_str_utf8dup(m_inspect(vm, v)));
                break;
            }

            /* — generators: the two handoffs — */

            case OP_GEN_PSTART: {
                /* the end of the parameter prologue. Two lives:
                 * - the call-time ghost (retPc == ABSORB_BOUNDARY): the
                 * arguments were bound now (spec ES2016), so park the
                 * captured parameter window into the node — resumePc
                 * points at this op — and unwind to the g() call
                 * site, which hands the caller the face;
                 * - the fresh-drive resume (retPc == YIELD_BOUNDARY):
                 * the first next() pushed its (ignored) value —
                 * drop it and flow into the body. */
                Frame* fr = &vm->frames[vm->fcount - 1];
                if (fr->retPc == ABSORB_BOUNDARY) {
                    if (fr->genNode == M_UNDEFINED)
                        m_fatal("corrupt bytecode: generator prologue "
                                "without a node");
                    MGenerator* g = (MGenerator*)m_as_ptr(fr->genNode);
                    uint32_t floor = vm->fcount - 1;
                    MSuspend* s = gen_capture(vm, floor, pc, 0);
                    s->fresh = 1;
                    g->sus = s;
                    g->state = M_GEN_FRESH;
                    Frame* fl = &vm->frames[vm->fcount - 1];
                    nHandlers = fl->handlerEntry;
                    if (nHandlers > 0 && fl->retPc == ABSORB_BOUNDARY)
                        nHandlers--; /* the armed ghost absorb handler */
                    vm->fcount = floor;
                    vm->unit = fl->retUnit;
                    vm->base = fl->retBase;
                    vm->fn = fl->retFn;
                    vm->thisVal = fl->retThis;
                    vm->checkpointHead = cp.next;
                    return M_UNDEFINED; /* the call site reads the node */
                }
                (void)pop(vm); /* the injected first next() value — chaff */
                break;
            }

            case OP_YIELD: {
                Frame* ff = &vm->frames[vm->fcount - 1];
                if (ff->genNode == M_UNDEFINED)
                    m_fatal("corrupt bytecode: yield outside a generator");
                MGenerator* g = (MGenerator*)m_as_ptr(ff->genNode);
                MValue v = pop(vm); /* the yielded operand (const-pushed
                                       when the yield stood naked)      */
                if (g->isAsync) {
                    /* — Yield(arg) is AsyncGeneratorYield(                     * Await(arg)) (spec 27.8.3.7 + 27.9.3.8): every
                     * async yield awaits its operand at the yield
                     * statement, promise or not. The frame parks on
                     * the operand's promise exactly like OP_AWAIT's
                     * async-generator arm (one microtask hop), tagged
                     * yieldDrain so the resumption settles the HEAD
                     * request with the awaited value (CompleteStep)
                     * and a queued request continues the body
                     * synchronously with its completion
                     * (UnwrapYieldResumption) — else the frames
                     * re-park as suspended-yield. The old synchronous
                     * settle + inline FIFO drain jumped the queue:
                     * item2/item3 capabilities settled inside next()
                     * #2/#3 and their reactions outrun item1's in the
                     * Promise.all interleaving (the two remainder
                     * rows). */
                    MPromise* target;
                    MValue thenFn = M_UNDEFINED;
                    int isThenable = 0;
                    if (m_is_promise(v)) {
                        target = m_as_promise(v);
                    } else if (m_is_obj(v)) {
                        int gthrew = 0;
                        MValue tv = m_call_absorbing(vm,
                            m_fn_value(m_native_fn_at(vm,
                                m_registry_offset(MREG_PROMISE_INTERNAL, 5))),
                            v, &gthrew);
                        if (gthrew) {
                            target = m_promise_new();
                            m_promise_mark_handled(vm, target);
                            m_promise_settle(vm, target, 2, tv);
                        } else if (m_is_fn(tv)) {
                            target = m_promise_new();
                            m_promise_mark_handled(vm, target);
                            thenFn = tv;
                            isThenable = 1;
                        } else {
                            target = m_promise_new();
                            m_promise_settle(vm, target, 1, v);
                        }
                    } else {
                        target = m_promise_new();
                        m_promise_settle(vm, target, 1, v);
                    }
                    /* a yielded promise is a handled promise */
                    m_promise_mark_handled(vm, target);
                    MSuspend* s0 = gen_capture(vm, ff->genFloor,
                                               in.a, in.b);
                    s0->yieldDrain = 1;
                    g->state = M_GEN_AWAITING;
                    m_promise_await_suspend(vm, target, s0);
                    if (isThenable)
                        m_promise_thenable_job(vm, target, thenFn, v);
                    /* driving stays 1 — the pending-await invariant:
                     * next()/return()/throw() only enqueue while the
                     * body is parked here (gen_adrive's early return);
                     * the await's reaction drains the queue */
                    Frame* fl0 = &vm->frames[ff->genFloor];
                    nHandlers = fl0->handlerEntry;
                    vm->fcount = ff->genFloor;
                    vm->unit = fl0->retUnit;
                    vm->base = fl0->retBase;
                    vm->fn = fl0->retFn;
                    vm->thisVal = fl0->retThis;
                    vm->checkpointHead = cp.next;
                    return M_UNDEFINED;
                }
                g->sus = gen_capture(vm, ff->genFloor, in.a, in.b);
                g->state = M_GEN_YIELD;
                /* the handoff: capture parked everything (the whole
                 * window's cells closed into their tables), so unwind
                 * exactly like the C-boundary return — restore the
                 * floor's saved registers (the drive context), drop
                 * every frame above it, disarm its handlers, hand v to
                 * the C driver. gen_completion tells yield-vs-done. */
                Frame* fl = &vm->frames[ff->genFloor];
                nHandlers = fl->handlerEntry;
                vm->fcount = ff->genFloor;
                vm->unit = fl->retUnit;
                vm->base = fl->retBase;
                vm->fn = fl->retFn;
                vm->thisVal = fl->retThis;
                vm->checkpointHead = cp.next;
                return v;
            }

            case OP_YIELD_STAR: {
                Frame* ff = &vm->frames[vm->fcount - 1];
                if (ff->genNode == M_UNDEFINED)
                    m_fatal("corrupt bytecode: yield* outside a generator");
                MGenerator* g = (MGenerator*)m_as_ptr(ff->genNode);
                MValue src = pop(vm); /* the delegate source */
                if (g->isAsync)
                    /* the out-of-profile cut: yield-star in an async
                     * generator refuses loudly — sync delegates would
                     * need the whole drive's deleg machinery rebuilt on
                     * the request queue, async delegates the await-drive;
                     * both out-of-profile together as the async-yield-star
                     * tier. Boundary-classed by phrase */
                    m_throw_named(vm, "TypeError",
                                  "async yield-star is not in the Mikro "
                                  "profile (await the async-yield-star "
                                  "tier)");
                /* GetIterator — for-of's exact boot + refusal texts */
                MValue method = get_prop_key(vm, src, iter_boot_symbol(vm));
                if (!m_is_fn(method)) {
                    MString* shown = m_is_obj(src) || m_is_set(src)
                                     ? m_inspect(vm, src) : m_value_string(src);
                    m_throw_named(vm, "TypeError", "%s is not iterable",
                                  m_str_utf8dup(shown));
                }
                int bthrew = 0;
                MValue bootBound = m_fn_bind(vm, method, &src, 1);
                MValue itv = m_call_absorbing(vm, bootBound, M_UNDEFINED,
                                              &bthrew);
                if (bthrew)
                    m_throw(vm, itv); /* GetIterator abrupt: the body's site */
                if (!m_is_obj(itv) && !m_is_arr(itv) && !m_is_fn(itv) &&
                    !m_is_map(itv) && !m_is_set(itv))
                    m_throw_named(vm,
                                  "TypeError",
                                  "Result of the Symbol.iterator method "
                                  "is not an object");
                g->delegate = itv;
                g->state = M_GEN_DELEG;
                /* detach the parked capture for the inline first-pull
                 * march: every abrupt from here unwinds into the body
                 * (its try/catch sees it) — the park must not leak to
                 * the epilogue; an intermediate result re-attaches it
                 * before handing out */
                g->sus = gen_capture(vm, ff->genFloor, in.a, in.b);
                MSuspend* s = g->sus;
                g->sus = NULL;
                /* the first pull — received is NormalCompletion(undefined);
                 * the delegate's next method is read once per delegation
                 * (node's one-read law, probed: three pulls read the
                 * getter exactly once) and cached for the drives */
                MValue nextFn = get_prop_key(
                    vm, itv, m_ptr_value(m_key_ascii("next")));
                if (!m_is_fn(nextFn)) {
                    suspend_free(s);
                    g->state = M_GEN_YIELD;
                    m_throw_named(vm, "TypeError",
                                  "The iterator does not have a next "
                                  "method (Mikro profile text)");
                }
                g->delegateNext = nextFn;
                int nthrew = 0;
                MValue bound = m_fn_bind(vm, nextFn, &itv, 1);
                MValue res = m_call_absorbing(vm, bound, M_UNDEFINED,
                                              &nthrew);
                if (nthrew) {
                    suspend_free(s);
                    g->state = M_GEN_YIELD;
                    m_throw(vm, res); /* the delegate's own error
                                    lands in the body (its try/catch)  */
                }
                if (!value_is_object_like(res)) {
                    suspend_free(s);
                    g->state = M_GEN_YIELD;
                    m_throw_named(vm, "TypeError",
                                  "Iterator result %s is not an object",
                                  m_str_utf8dup(m_inspect(vm, res)));
                }
                /* IteratorComplete — once, and throws land in the body:
                 * the handlers are armed (we are inside the body) and
                 * the capture is detached, so no park leaks to the
                 * epilogue */
                MValue doneV = get_prop_key(
                    vm, res, m_ptr_value(m_key_ascii("done")));
                if (!m_truthy(doneV)) {
                    /* intermediate yield: the delegate's own result
                     * object is the answer (node's identity law) —
                     * hand it out verbatim; .value is never read */
                    g->sus = s;
                    g->passThrough = res;
                    Frame* fl = &vm->frames[ff->genFloor];
                    nHandlers = fl->handlerEntry;
                    vm->fcount = ff->genFloor;
                    vm->unit = fl->retUnit;
                    vm->base = fl->retBase;
                    vm->fn = fl->retFn;
                    vm->thisVal = fl->retThis;
                    vm->checkpointHead = cp.next;
                    return res;
                }
                /* exhausted: the yield* expression attains the value —
                 * the body continues at the resume target (in.a is the
                 * continuation, not the next physical instruction: the
                 * return thunk sits there and fell through into it
                 */
                suspend_free(s); /* the detached capture */
                g->delegate = M_UNDEFINED;
                g->delegateNext = M_UNDEFINED;
                g->state = M_GEN_YIELD; /* the body owns completion */
                push(vm, get_prop_key(
                    vm, res, m_ptr_value(m_key_ascii("value"))));
                pc = in.a - 1; /* loop's pc++ pre-increments */
                break;
            }

            case OP_THROW: {
                MValue v = pop(vm);
                m_throw(vm, v);
            } /* unreachable: m_throw does not return */

            case OP_CONST_RETURN:
                /* the fused const;return pair. RETURN_THIS and
                 * CTOR_RETURN fall through to the return body below —
                 * this arm lives outside their chain and jumps to the
                 * body's entry label instead: identical entry point,
                 * identical semantics. */
                push(vm, vm->unit->pool[in.a]);
                goto return_body;

            case OP_RETURN_THIS:
                /* constructor fall-off returns the instance */
                push(vm, frame_this(vm));
                /* fall through */
            case OP_CTOR_RETURN:
                /* the completion value flows unchanged to the construct
                 * boundary (the isConstruct handling at frame exit):
                 * the TypeError / ReferenceError / instance-substitution
                 * discipline lives there — outside the body, so the
                 * spec's "not catchable by the body's try" holds */
                /* fall through */
            case OP_RETURN: {
            return_body: ; /* C11: a label fronts a statement, not a decl */
                MValue v = pop(vm);
                {   /* a pending return completion passing through finally
                     * frames: each CALL_BOUNDARY frame marked at resume
                     * unwinds now (the completion rides v, not the
                     * wrapper's return channel — the wrapper call site
                     * would OP_POP it away) */
                    Frame* ff3 = vm->fcount > 0 ? &vm->frames[vm->fcount - 1]
                                                : NULL;
                    int unwound = 0;
                    while (ff3 && ff3->retThrough && vm->fcount > 0) {
                        close_upvalues(vm, vm->base);
                        vm->unit = ff3->retUnit;
                        vm->base = ff3->retBase;
                        vm->fn = ff3->retFn;
                        vm->thisVal = ff3->retThis;
                        vm->fcount--;
                        unwound = 1;
                        ff3 = vm->fcount > 0 ? &vm->frames[vm->fcount - 1]
                                             : NULL;
                    }
                    if (unwound)
                        vm->checkpointHead = cp.next;
                }
                {   /*    an async generator body's return:
                     * the head request settles {value, done: true} (a
                     * promise value adopted per the await-value law),
                     * the queue drains with the done-state laws, and
                     * the boundary unwind hands nothing back — the
                     * drive or reaction runner owns this exec level.
                     * Runs before the plain-async block or it would
                     * resolve the request promise unboxed */
                    Frame* ff = &vm->frames[vm->fcount - 1];
                    if (ff->genNode != M_UNDEFINED &&
                        ff->retPc == YIELD_BOUNDARY &&
                        ff->genFloor == vm->fcount - 1) {
                        MGenerator* g =
                            (MGenerator*)m_as_ptr(ff->genNode);
                        MPromise* reqP = m_is_promise(g->curReq)
                            ? m_as_promise(g->curReq) : NULL;
                        if (reqP) {
                            ag_resolve_req(vm, reqP, v, 1);
                            g->curReq = M_UNDEFINED;
                        }
                        g->done = 1;
                        g->state = M_GEN_DONE;
                        g->driving = 0;
                        ag_drain_done(vm, g);
                        /* the window's cells close over [base, sp) */
                        close_upvalues(vm, vm->base);
                        nHandlers = ff->handlerEntry;
                        vm->unit = ff->retUnit;
                        vm->base = ff->retBase;
                        vm->fn = ff->retFn;
                        vm->thisVal = ff->retThis;
                        vm->fcount--;
                        vm->checkpointHead = cp.next;
                        return v; /* the C level discards the value */
                    }
                }
                {   /* async function frame: its return value resolves its
                     * promise; the call site receives the promise. The
                     * full [[Resolve]](resolution) law runs — a
                     * non-promise object resolution (incl. arrays with
                     * own `then`) enqueues the thenable job, a Get abrupt
                     * rejects with the abrupt value. Settling with the raw
                     * thenable would bypass assimilation. */
                    Frame* ff = &vm->frames[vm->fcount - 1];
                    if (ff->asyncPromise != M_UNDEFINED) {
                        MValue ap = ff->asyncPromise;
                        ff->asyncPromise = M_UNDEFINED;
                        if (m_is_promise(v)) {
                            /* sec-promise-resolve, IsPromise arm: Get(v, "constructor")
                             * under absorb is observable — a poisoned getter rejects
                             * this async promise with the abrupt value (node-true,
                             * asret8/9). SameValue(ctor, %Promise%) rides; otherwise
                             * NewPromiseCapability(%Promise%) + Call(resolve, v) and
                             * the async promise adopts the capability promise (node's
                             * one-hop mint) */
                            int isAbrupt = 0;
                            MValue resolution =
                                m_promise_resolve_value_capture(vm, v, &isAbrupt);
                            if (isAbrupt)
                                m_promise_settle(vm, m_as_promise(ap), 2, resolution);
                            else if (m_is_promise(resolution))
                                m_promise_adopt(vm, m_as_promise(ap),
                                                m_as_promise(resolution));
                            else
                                m_promise_settle(vm, m_as_promise(ap), 1, resolution);
                        } else if (spec_is_object(v)) {
                            int gthrew = 0;
                            MValue tv = m_call_absorbing(vm,
                                m_fn_value(m_native_fn_at(vm,
                                    m_registry_offset(MREG_PROMISE_INTERNAL, 5))),
                                v, &gthrew);
                            if (gthrew)
                                m_promise_settle(vm, m_as_promise(ap), 2, tv);
                            else if (m_is_fn(tv))
                                m_promise_thenable_job(vm, m_as_promise(ap), tv, v);
                            else
                                m_promise_settle(vm, m_as_promise(ap), 1, v);
                        }
                        else
                            m_promise_settle(vm, m_as_promise(ap), 1, v);
                        v = ap;
                    }
                }
                if (vm->fcount > 0) {
                    Frame* fr = &vm->frames[vm->fcount - 1];
                    nHandlers = fr->handlerEntry;
                    /* an absorb boundary armed its claim handler before
                     * the handler frame existed; the frame's own
                     * handlerEntry includes it, so disarm it alongside
                     * the frame or every absorb leaks a stale handler */
                    if (fr->retPc == ABSORB_BOUNDARY && nHandlers > 0)
                        nHandlers--;
                }
                if (vm->fcount > 0 && vm->frames[vm->fcount - 1].isConstruct &&
                    !spec_is_object(v)) {
                    /* spec [[Construct]]: the decision is made here —
                     * at the boundary, uncatchable inside the body's
                     * try (`try { return 0; } catch {…}` must
                     * propagate the TypeError) */
                    MThisCell* c = current_this_cell(vm);
                    if (c) {
                        /* derived: undefined yields the this-binding;
                         * any other non-object throws TypeError; a
                         * never-bound cell throws ReferenceError even
                         * at bare return */
                        if (v != M_UNDEFINED)
                            m_throw_named(vm, "TypeError",
                                "Derived constructors may only return "
                                "object or undefined");
                        if (m_is_uninitialized(c->binding))
                            m_throw_named(vm, "ReferenceError",
                                          "Must call super constructor in "
                                          "derived class before accessing "
                                          "'this' or returning from "
                                          "derived constructor");
                        v = c->binding;
                    } else {
                        /* base: the fresh instance wins silently */
                        v = vm->thisVal;
                    }
                }
                /* a super(...) boundary: the super constructor's result
                 * binds to the derived frame's `this`; the super()
                 * expression itself evaluates to the constructed object
                 * (test262 + node-probed; the BindThisValue abstraction
                 * returns its argument). The derived side may be a
                 * lexical arrow — the binding lands in the shared
                 * this-cell so the ctor's later reads see it (register
                 * restore alone would be stale). */
                MValue supBound = M_UNDEFINED;
                int superBind = 0;
                int superRebind = 0;
                if (vm->fcount > 0 && vm->frames[vm->fcount - 1].isSuperCall) {
                    superRebind = vm->frames[vm->fcount - 1].superRebind;
                    supBound = v;
                    superBind = 1;
                }
                if (vm->fcount == 0)
                    m_fatal("corrupt bytecode: return outside a function");
                Frame* f = &vm->frames[vm->fcount - 1];
                if (f->retPc == CALL_BOUNDARY || f->retPc == ABSORB_BOUNDARY ||
                    f->retPc == YIELD_BOUNDARY) {
                    /* a nested m_call_value boundary: unwind this frame and
                     * hand control back to the C caller. The interpreter
                     * state it resumes is the caller's, saved in the frame
                     * — restore it, or the outer loop keeps executing the
                     * callee's unit at outer pcs (heap garbage as code). */
                    close_upvalues(vm, vm->base);
                    vm->unit = f->retUnit;
                    vm->base = f->retBase;
                    vm->fn = f->retFn;
                    vm->thisVal = f->retThis;
                    if (superBind) {
                        if (superRebind) /* parent ran; double-bind throws */
                            m_throw_named(vm, "ReferenceError",
                                          "Super constructor may only be "
                                          "called once");
                        bind_this_cell(vm, supBound);
                    }
                    vm->fcount--;
                    vm->checkpointHead = cp.next;
                    return v;
                }
                vm->fcount--;
                close_upvalues(vm, vm->base); /* capture cells of the dying frame */
                vm->unit = f->retUnit;
                vm->base = f->retBase;
                vm->fn = f->retFn;
                vm->thisVal = f->retThis;
                if (superBind) {
                    if (superRebind) /* parent ran; double-bind throws */
                        m_throw_named(vm, "ReferenceError",
                                      "Super constructor may only be "
                                      "called once");
                    bind_this_cell(vm, supBound);
                }
                vm->sp = f->retSp; /* callee's slot becomes the result's home */
                pc = f->retPc - 1;
                push(vm, v);
                break;
            }

            case OP_CLOSURE: {
                FnDef* def = &vm->root->functions[in.a];
                MFn* fn = gc_alloc(GC_FN, sizeof(MFn) + sizeof(MUpvalue*) * (size_t)(in.b + 1));
                fn->name = def->name;
                fn->idx = in.a;
                fn->nUp = in.b;
                fn->thisv = def->isArrow ? vm->thisVal : M_UNDEFINED;
                fn->lexThis = NULL;
                if (def->isArrow) {
                    /* an arrow created inside a derived ctor captures the
                     * invocation's shared this-binding home — the spec's
                     * captured function environment, alive past the ctor
                     * (late `super()` rejections stay truthful) */
                    if (vm->fn && !(vm->fn->idx & MFN_NATIVE) &&
                        vm->root->functions[vm->fn->idx].isArrow)
                        fn->lexThis = vm->fn->lexThis; /* nested arrow chain */
                    else if (vm->fcount > 0)
                        fn->lexThis = vm->frames[vm->fcount - 1].thisCell;
                }
                fn->boundTarget = NULL;
                fn->boundThis = M_UNDEFINED;
                fn->boundArgs = M_UNDEFINED;
                /* the [[HomeObject]]. An arrow mints inside
                 * whatever unit is running — it inherits that unit's
                 * home (spec: arrows have no home of their own; the
                 * enclosing method's is inherited). Non-arrow units get
                 * no home at mint; method/literal homes attach at their
                 * objects' mint points. */
                /* arrows inherit the enclosing unit's home (spec:
                 * arrows have no home of their own); the finally
                 * trampoline (homeKind 4) inherits likewise */
                fn->home = ((def->isArrow || def->homeKind == 4) &&
                            vm->fn && vm->fn->home != M_UNDEFINED)
                               ? vm->fn->home : M_UNDEFINED;
                /* tier (deviations §32): the private brand chain. Any
                 * closure minted while a class evaluation is open in
                 * this frame (OP_MINT_BRAND on frames[].pendingBrand)
                 * binds that evaluation's BrandNode — every member,
                 * key thunk, static block, static-field/FK_INIT thunk,
                 * the ctor itself, and every lexical arrow minted in
                 * the class body. Outside one, it inherits the
                 * enclosing unit's chain (the arrow lexical-inheritance
                 * law, mirroring the home rule above). */
                {
                    Frame* curF = &vm->frames[vm->fcount - 1];
                    fn->brands = curF->pendingBrand
                        ? curF->pendingBrand
                        : (vm->fn ? vm->fn->brands : NULL);
                }
                /* the toString span [def.spanStart, spanEnd) —
                 * byte offsets into the borrowed root source */
                fn->srcText = vm->root && vm->root->src ? vm->root->src : NULL;
                fn->srcStart = def->spanStart;
                fn->srcEnd = def->spanEnd;
                fn->level = 0;
                fn->natfn = NULL; /* closures dispatch through frames,
                    never the resident path */
                for (uint32_t i = 0; i < in.b; i++) {
                    UpvalueDesc* d = &def->up[i];
                    if (d->isLocal) {
                        fn->up[i] = capture_upvalue(vm, vm->base + d->index);
                    } else {
                        if (!vm->fn) m_fatal("corrupt bytecode: upvalue outside function");
                        fn->up[i] = vm->fn->up[d->index];
                    }
                }
                push(vm, m_fn_value(fn));
                break;
            }

            case OP_NEWARR: {
                if (vm->sp < in.a) m_fatal("stack underflow in array literal");
                MArray* a = m_array_new();
                if (in.a) {
                    m_array_resize(a, in.a);
                    for (uint32_t i = 0; i < in.a; i++)
                        a->items[i] = vm->stack[vm->sp - in.a + i];
                }
                vm->sp -= in.a;
                push(vm, m_arr_value(a));
                break;
            }

            case OP_NEW_REGEXP: {
                /* a RegExp literal: the face through the shared planter
                 * — the whole surface (sorted flags, booleans,
                 * writable lastIndex) lands identically to the ctor */
                MString* source = m_as_string(vm->unit->pool[in.a]);
                MString* flags = m_as_string(vm->unit->pool[in.b]);
                unsigned flagsWord = 0;
                for (uint32_t k = 0; k < flags->len; k++) {
                    switch (flags->units[k]) {
                        case 'i': flagsWord |= RE_F_ICASE; break;
                        case 'g': flagsWord |= RE_F_GLOBAL; break;
                        case 'm': flagsWord |= RE_F_MULTILINE; break;
                        case 's': flagsWord |= RE_F_DOTALL; break;
                        case 'y': flagsWord |= RE_F_STICKY; break;
                        case 'u': flagsWord |= RE_F_UNICODE; break;
                        default: break;
                    }
                }
                MObject* o = m_regexp_face_new(vm, NULL, source, flagsWord);
                push(vm, m_obj_value(o));
                break;
            }

            case OP_NEWOBJ: {
                uint32_t pairs = in.a * 2;
                if (vm->sp < pairs) m_fatal("stack underflow in object literal");
                MObject* o = m_object_new();
                /* the object-chain foundation — every plain
                 * literal closes on the canonical Object.prototype
                 * (node's getPrototypeOf/instanceof law) */
                o->proto = m_object_proto_object();
                for (uint32_t i = 0; i < in.a; i++) {
                    MValue k = vm->stack[vm->sp - pairs + 2 * i];
                    MValue v = vm->stack[vm->sp - pairs + 2 * i + 1];
                    if (!m_is_string(k)) m_fatal("corrupt bytecode: non-string key");
                    m_object_set(o, k, v);
                    /* literal members' [[HomeObject]] — the
                     * literal itself (spec: the home of a method or
                     * accessor is the object the definition appears in) */
                    if (m_is_fn(v) && fn_homekind(vm, m_as_fn(v)) == 1)
                        m_as_fn(v)->home = m_obj_value(o);
                }
                vm->sp -= pairs;
                push(vm, m_obj_value(o));
                break;
            }

            /* — patterns & spreads — */

            case OP_ARR_APPEND: {
                MValue val = pop(vm);
                MValue av = pop(vm);
                if (!m_is_arr(av)) m_fatal("corrupt bytecode: APPEND on non-array");
                MArray* a = m_as_arr(av);
                if (a->len >= ARRAY_MAX_LEN)
                    m_throw_named(vm, "RangeError",
                                  "array length exceeds slice ceiling");
                m_array_resize(a, a->len + 1);
                a->items[a->len - 1] = val;
                push(vm, av);
                break;
            }

            case OP_ARR_SPREAD: {
                MValue src = pop(vm);
                MValue av = pop(vm);
                if (!m_is_arr(av)) m_fatal("corrupt bytecode: ARR_SPREAD on non-array");
                MArray* a = m_as_arr(av);
                if (m_is_arr(src)) {
                    MArray* s = m_as_arr(src);
                    if ((uint64_t)a->len + s->len >= ARRAY_MAX_LEN)
                        m_throw_named(vm, "RangeError",
                                  "array length exceeds slice ceiling");
                    m_array_resize(a, a->len + s->len);
                    for (uint32_t i = 0; i < s->len; i++) {
                        MValue sv = s->items[i];
                        /* spec: the iterator face converts holes to
                         * undefined ([...[,,1]] is [undefined,undefined,1]) */
                        a->items[a->len - s->len + i] =
                            sv == M_HOLE ? M_UNDEFINED : sv;
                    }
                } else if (m_is_string(src)) {
                    MString* s = m_as_string(src);
                    if ((uint64_t)a->len + s->len >= ARRAY_MAX_LEN)
                        m_throw_named(vm, "RangeError",
                                  "array length exceeds slice ceiling");
                    /* code-point elements: pairs count once, like
                     * every iteration face (deviation 15 keeps the
                     * array-index lens per-unit) */
                    uint32_t cpe = 0;
                    for (uint32_t i = 0; i < s->len;) {
                        uint32_t st_ = m_string_iter_step(s, i);
                        i += st_;
                        cpe++;
                    }
                    m_array_resize(a, a->len + cpe);
                    uint32_t w2 = 0;
                    for (uint32_t i = 0; i < s->len;) {
                        uint32_t st_ = m_string_iter_step(s, i);
                        a->items[a->len - cpe + w2++] =
                            m_ptr_value(m_string_units(s->units + i, st_));
                        i += st_;
                    }
                } else if (m_is_set(src) && !((MSet*)m_as_set(src))->weak) {
                    /* deviation 15's array-index lens: [new Set(x)] -> values */
                    MSet* st = (MSet*)m_as_set(src);
                    if ((uint64_t)a->len + st->len >= ARRAY_MAX_LEN)
                        m_throw_named(vm, "RangeError",
                                  "array length exceeds slice ceiling");
                    m_array_resize(a, a->len + st->len);
                    for (uint32_t i = 0; i < st->len; i++)
                        a->items[a->len - st->len + i] = st->items[i];
                } else if (m_is_map(src)) {
                    /* [..map] -> [k, v] entries, like Array.from(map) */
                    MMap* mp = (MMap*)m_as_map(src);
                    if ((uint64_t)a->len + mp->len >= ARRAY_MAX_LEN)
                        m_throw_named(vm, "RangeError",
                                  "array length exceeds slice ceiling");
                    m_array_resize(a, a->len + mp->len);
                    for (uint32_t i = 0; i < mp->len; i++) {
                        MArray* pair = m_array_new();
                        m_array_resize(pair, 2);
                        pair->items[0] = mp->keys[i];
                        pair->items[1] = mp->vals[i];
                        a->items[a->len - mp->len + i] = m_arr_value(pair);
                    }
                } else if (iter_is_iterable(vm, src)) {
                    /* protocol-driven spreads in array
                     * literals (node: [..iterable] collects next()-wise) */
                    MArray* extra = m_array_new();
                    iter_collect(vm, src, extra);
                    if ((uint64_t)a->len + extra->len >= ARRAY_MAX_LEN)
                        m_throw_named(vm, "RangeError",
                                      "array length exceeds slice ceiling");
                    m_array_resize(a, a->len + extra->len);
                    for (uint32_t i = 0; i < extra->len; i++)
                        a->items[a->len - extra->len + i] = extra->items[i];
                } else {
                    m_throw_named(vm, "TypeError", "%s is not iterable",
                                  m_str_utf8dup(m_is_obj(src)
                                                    ? m_inspect(vm, src)
                                                    : m_value_string(src)));
                }
                push(vm, av);
                break;
            }

            case OP_ARR_REST: {
                /* destructuring rest: [src] -> new array of [from, len);
                 * non-iterables rest to empty, like for-of iterating zero
                 * times (the documented deviation) */
                MValue src = pop(vm);
                MArray* r = m_array_new();
                if (m_is_arr(src)) {
                    MArray* s = m_as_arr(src);
                    uint32_t from = in.a < s->len ? in.a : s->len;
                    m_array_resize(r, s->len - from);
                    for (uint32_t i = from; i < s->len; i++)
                        r->items[i - from] = s->items[i];
                } else if (m_is_string(src)) {
                    MString* s = m_as_string(src);
                    /* the rest iterator: code points from the unit
                     * offset in.a (compile-validated small) */
                    uint32_t u = 0;
                    while (u < s->len && u < in.a) {
                        u += m_string_iter_step(s, u);
                    }
                    uint32_t total = 0;
                    for (uint32_t i = u; i < s->len;) {
                        i += m_string_iter_step(s, i);
                        total++;
                    }
                    m_array_resize(r, total);
                    uint32_t w3 = 0;
                    for (uint32_t i = u; i < s->len;) {
                        uint32_t st_ = m_string_iter_step(s, i);
                        r->items[w3++] =
                            m_ptr_value(m_string_units(s->units + i, st_));
                        i += st_;
                    }
                }
                push(vm, m_arr_value(r));
                break;
            }

            case OP_OBJ_PUSH: {
                MValue val = pop(vm);
                MValue ov = pop(vm);
                if (!m_is_obj(ov)) m_fatal("corrupt bytecode: OBJ_PUSH on non-object");
                m_object_set(m_as_obj(ov), vm->unit->pool[in.a], val);
                /* literal member [[HomeObject]] = the literal */
                if (m_is_fn(val) && fn_homekind(vm, m_as_fn(val)) == 1)
                    m_as_fn(val)->home = ov;
                push(vm, ov);
                break;
            }

            case OP_GET_GLOBAL_DYNAMIC: {
                /* an undeclared name: the spec's runtime ReferenceError
                 * at the execution point — catchable by live code, unlike
                 * the compile-time rejection this replaces. The name is
                 * statically known to be absent (globals are a fixed,
                 * materialized set), so every execution throws. */
                MString* nm = m_as_string(vm->unit->pool[in.a]);
                /* node 26 ESM renders the bare name unquoted */
                m_throw_named(vm, "ReferenceError", "%s is not defined",
                              m_str_utf8dup(nm));
                break;
            }

            case OP_SET_GLOBAL_DYNAMIC: {
                /* strict-mode assignment to an undeclared name: PutValue
                 * fails after the rhs evaluated, per spec order */
                pop(vm); /* the rhs value, already evaluated */
                MString* nm = m_as_string(vm->unit->pool[in.a]);
                m_throw_named(vm, "ReferenceError",
                              "assignment to undeclared '%s'",
                              m_str_utf8dup(nm));
                break;
            }

            case OP_GET_INDEX_KEEP: {
                MValue key = pop(vm);
                MValue obj = pop(vm);
                MValue v = get_index(vm, obj, key);
                push(vm, obj);
                push(vm, v);
                break;
            }

            case OP_OBJ_ACCESSOR: {
                MValue setv = pop(vm);
                MValue getv = pop(vm);
                MValue keyv = pop(vm);
                MValue objv = pop(vm);
                MObject* target = NULL;
                if (m_is_obj(objv)) target = m_as_obj(objv);
                else if (m_is_fn(objv)) {
                    /* class statics: the props side-object owns accessors */
                    FnProp* p = m_fnprops_attach(vm, m_as_fn(objv));
                    if (!p->props) p->props = m_object_new();
                    target = p->props;
                } else {
                    m_throw_named(vm, "TypeError",
                                  "accessors target objects only");
                }
                /* accessor [[HomeObject]] — literal/instance
                 * accessors home on the target object (the literal, or
                 * the class's methods object); static accessors home on
                 * the class constructor itself */
                for (int side = 0; side < 2; side++) {
                    MValue cv = side ? setv : getv;
                    if (!m_is_fn(cv)) continue;
                    uint8_t hk = fn_homekind(vm, m_as_fn(cv));
                    if (m_is_obj(objv) && (hk == 1 || hk == 2))
                        m_as_fn(cv)->home = m_obj_value(target);
                    else if (m_is_fn(objv) && hk == 3)
                        m_as_fn(cv)->home = objv;
                }
                /* a symbol accessor key keeps its identity (the tier's
                 * storage is symbolic); brand names render the Symbol
                 * form, like every key-text site. The coercion itself
                 * runs the throwing spec protocol (ToPropertyKey) —
                 * an abrupt key throws out of the mint */
                int symKeyv = m_is_sym(keyv);
                if (!m_is_string(keyv) && !symKeyv) {
                    keyv = m_key_to_string(vm, keyv);
                    symKeyv = m_is_sym(keyv);
                }
                /* spec SetFunctionName for accessor definitions: the
                 * getter brands "get <key>", the setter "set <key>" —
                 * const and computed keys alike (the VM is the one
                 * place that knows the final key text) */
                {
                    /* the brand text: strings "get <key>", symbols
                     * "get [<desc>]" (V8's SetFunctionName bracket form) */
                    char* knb = NULL;
                    if (symKeyv) {
                        MSymbol* sy = m_as_sym(keyv);
                        if (!sy->desc) {
                            /* V8 truth: an undescribed symbol brands
                             * bare ("get "), no bracket form */
                            knb = malloc(1);
                            if (!knb) m_fatal("out of memory");
                            knb[0] = '\0';
                        } else {
                            knb = malloc(strlen(sy->desc) + 3);
                            if (!knb) m_fatal("out of memory");
                            sprintf(knb, "[%s]", sy->desc);
                        }
                    } else {
                        knb = m_str_utf8dup(m_as_string(keyv));
                    }
                    if (getv != M_UNDEFINED && m_is_fn(getv)) {
                        char* b = malloc(4 + strlen(knb) + 1);
                        if (!b) m_fatal("out of memory");
                        memcpy(b, "get ", 4);
                        memcpy(b + 4, knb, strlen(knb) + 1);
                        m_as_fn(getv)->name = b;
                    }
                    if (setv != M_UNDEFINED && m_is_fn(setv)) {
                        char* b = malloc(4 + strlen(knb) + 1);
                        if (!b) m_fatal("out of memory");
                        memcpy(b, "set ", 4);
                        memcpy(b + 4, knb, strlen(knb) + 1);
                        m_as_fn(setv)->name = b;
                    }
                    free(knb);
                }
                /* literal merge: get-x/set-x arrive as two installs; an
                 * M_UNDEFINED side means "this install defines the other
                 * side" — keep the existing one (spec replace semantics
                 * belong to defineProperty, one layer up in the model) */
                MAccessor* prior = m_object_find_accessor(target, keyv);
                if (prior) {
                    if (getv != M_UNDEFINED) prior->get = getv;
                    if (setv != M_UNDEFINED) prior->set = setv;
                    if (in.b & 1) prior->attrs = MP_CONFIGURABLE;
                } else {
                    if (in.b & 1)
                        m_object_set_accessor_attrs(target, keyv, getv, setv,
                                                    MP_CONFIGURABLE);
                    else
                        m_object_set_accessor(target, keyv, getv, setv);
                }
                push(vm, objv);
                break;
            }

            case OP_SET_OBJ_PROTO: {
                MValue pv = pop(vm);
                MValue objv = pop(vm);
                if (m_is_obj(objv)) {
                    if (m_is_obj(pv))
                        m_as_obj(objv)->proto = m_as_obj(pv);
                    else if (pv == M_NULL)
                        m_as_obj(objv)->proto = NULL;
                    else if (m_is_fn(pv)) {
                        /* a function is a valid [[Prototype]] (spec: any
                         * object) — but the flat model's proto chain is
                         * MObject-typed; wiring an MFn* into it would
                         * corrupt every chain walk. The spec-observable
                         * face — obj.__proto__ === fn — survives as an
                         * own __proto__ slot (MP_PROTO_SLOT), which the
                         * intrinsic getter prefers. */
                        m_object_set_proto_slot(m_as_obj(objv),
                                     m_ptr_value(m_key_ascii("__proto__")),
                                     pv);
                    }
                    /* other primitives: ignored, per spec */
                }
                push(vm, objv);
                break;
            }

            case OP_FOR_ELEM: {
                /* for-of's element read: the string iterator yields code
                 * points (a surrogate pair is one element); every other
                 * receiver follows the index protocol unchanged */
                MValue coll = local(vm, in.a);
                MValue idxv = local(vm, in.b);
                if (m_is_string(coll)) {
                    MString* str = m_as_string(coll);
                    double d = m_to_number_value(vm, idxv);
                    uint32_t i = (uint32_t)d;
                    if (d < 0 || d >= (double)str->len) {
                        push(vm, M_UNDEFINED);
                        break;
                    }
                    uint32_t step = m_string_iter_step(str, i);
                    push(vm, m_ptr_value(m_string_units(str->units + i, step)));
                    break;
                }
                MValue v = get_index(vm, coll, idxv);
                push(vm, v);
                break;
            }

            case OP_FOR_STEP: {
                /* the index advance: strings step inside a surrogate
                 * pair (the next code point begins after the low), all
                 * other collections move by one */
                MValue coll = local(vm, in.a);
                uint32_t abs = vm->base + in.b;
                if (abs >= vm->sp) m_fatal("corrupt bytecode: local slot out of range");
                double d = m_as_double(vm->stack[abs]);
                uint32_t step = 1;
                if (m_is_string(coll)) {
                    MString* str = m_as_string(coll);
                    if (d >= 0 && d < (double)str->len)
                        step = m_string_iter_step(str, (uint32_t)d);
                }
                vm->stack[abs] = m_number_value(d + (double)step);
                break;
            }

            /* — the for-of iterator protocol — */

            case OP_FOR_OPEN: {
                /* kind-test: fast containers pass (the $iter local stays
                 * M_UNDEFINED); everything else must carry a callable
                 * Symbol.iterator through the chain, or it throws */
                uint32_t collAbs = vm->base + in.a;
                uint32_t iterAbs = vm->base + in.b;
                MValue coll = vm->stack[collAbs];
                /* strong Map/Set ride the iterator protocol, not the
                 * index lens: m_map_delete compacts the flat arrays,
                 * so a loop-entry length snapshot re-visits a slot the
                 * body already deleted (the map-contract bug). The
                 * minted iterator re-reads mp->len every step, which
                 * is the spec's delete-during-iteration law */
                if (m_is_map(coll) && !m_as_map(coll)->weak) {
                    MValue mitr = m_call_value(
                        vm, m_fn_value(m_native_fn_at(
                            vm, sSegOff[MREG_ITER_BUILTINS] + 4)),
                        coll, NULL, 0);
                    vm->stack[iterAbs] = m_for_of_mint_next(vm, mitr);
                    break;
                }
                if (m_is_set(coll) && !m_as_set(coll)->weak) {
                    MValue sitr = m_call_value(
                        vm, m_fn_value(m_native_fn_at(
                            vm, sSegOff[MREG_ITER_BUILTINS] + 2)),
                        coll, NULL, 0);
                    vm->stack[iterAbs] = m_for_of_mint_next(vm, sitr);
                    break;
                }
                /* the boot symbol @@iterator — one lookup, cached for
                 * every arm that follows */
                static MValue iterSym = M_UNDEFINED;
                if (iterSym == M_UNDEFINED) {
                    int gi = host_global_index("Symbol");
                    MValue sv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
                    if (m_is_fn(sv)) {
                        FnProp* fp = fnprops_find(m_as_fn(sv));
                        if (fp && fp->props)
                            iterSym = m_object_get(fp->props,
                                m_ptr_value(m_key_ascii("iterator")));
                    }
                }
                int fast = m_is_arr(coll) || m_is_string(coll) ||
                           m_is_buffer(coll) || m_is_typedarray(coll) ||
                           (m_is_obj(coll) && m_as_obj(coll)->isArgsCube);
                if (fast) {
                    /* the boot intrinsic @@iterators of the Array/String
                     * families (captured at plant time); the fast lens
                     * applies only while every link in the chain still
                     * resolves to them — a monkey-patch on the instance,
                     * the prototype or the intrinsic's own prototype
                     * drives the protocol instead (spec law) */
                    int fam = m_is_arr(coll) ? 0 : m_is_string(coll) ? 1 : -1;
                    MValue boot = fam == 0 ? sBootArrIter
                                 : fam == 1 ? sBootStrIter : M_UNDEFINED;
                    if (fam >= 0 && m_is_sym(iterSym) && boot != M_UNDEFINED) {
                        MValue objIter = get_prop_key(vm, coll, iterSym);
                        if (objIter != boot) {
                            if (m_is_fn(objIter)) {
                                MValue it = m_call_value(vm, objIter, coll, NULL, 0);
                                if (!m_is_obj(it) && !m_is_arr(it) &&
                                    !m_is_fn(it) && !m_is_map(it) && !m_is_set(it))
                                    m_throw_named(vm, "TypeError",
                                                  "Result of the Symbol.iterator "
                                                  "method is not an object");
                                vm->stack[iterAbs] = m_for_of_mint_next(vm, it);
                                break;
                            }
                            /* replaced with a non-function → the
                             * not-iterable refusal, like the general
                             * path */
                            MString* shown = m_is_obj(coll)
                                                 ? m_inspect(vm, coll)
                                                 : m_value_string(coll);
                            m_throw_named(vm, "TypeError", "%s is not iterable",
                                          m_str_utf8dup(shown));
                        }
                    }
                    break; /* fast lens */
                }
                if (m_is_sym(iterSym) && (m_is_obj(coll) || m_is_fn(coll))) {
                    MValue method = get_prop_key(vm, coll, iterSym);
                    if (m_is_fn(method)) {
                        MValue iter = m_call_value(vm, method, coll, NULL, 0);
                        if (!m_is_obj(iter) && !m_is_arr(iter) &&
                            !m_is_fn(iter) && !m_is_map(iter) && !m_is_set(iter))
                            m_throw_named(vm, "TypeError",
                                          "Result of the Symbol.iterator "
                                          "method is not an object");
                        vm->stack[iterAbs] = m_for_of_mint_next(vm, iter);
                        break;
                    }
                }
                /* node's refusal text: "<value> is not iterable" —
                 * objects show inspect's short form ("{}"), primitives
                 * their ToString; fn shapes are engine-worded */
                MString* shown = m_is_obj(coll)
                                     ? m_inspect(vm, coll)
                                     : m_value_string(coll);
                m_throw_named(vm, "TypeError", "%s is not iterable",
                              m_str_utf8dup(shown));
            }

            case OP_FOR_LEN: {
                /* fast: the chain-read "length" (the GET_PROP value
                 * exactly); protocol: +Infinity (i's parking on done
                 * ends the gate regardless of any real length prop) */
                if (local(vm, in.a) == M_UNDEFINED) {
                    push(vm, get_prop(vm, local(vm, in.b),
                                      m_key_ascii("length")));
                } else {
                    push(vm, m_number_value((double)INFINITY));
                }
                break;
            }

            case OP_ITER_ELEM: {
                /* protocol step; a nop for the fast containers (the
                 * FOR_ELEM stub value stands). Once the iterator read
                 * has latched done (the $i slot parks +Infinity), no
                 * further next() calls — the remaining positions bind
                 * undefined straight from the latch (spec IteratorStep
                 * short-circuits on [[done]]). An abrupt out of the
                 * next() call or the result read (a hostile next or a
                 * throwing `done`/`value` getter) latches [[done]] too:
                 * per spec those set [[done]]=true, so no close for
                 * this record — the checkpoint catches just that window
                 * and re-throws untouched */
                MValue iterV = local(vm, in.a);
                if (iterV == M_UNDEFINED) break;
                uint32_t iAbs = vm->base + in.b;
                if (iAbs >= vm->sp)
                    m_fatal("corrupt bytecode: local slot out of range");
                MValue idxV = vm->stack[iAbs];
                if (m_is_number(idxV)) {
                    double d = m_as_double(idxV);
                    if (isinf(d) && d > 0) {
                        push(vm, M_UNDEFINED);
                        break;
                    }
                }
                MCheckpoint cp;
                cp.next = vm->checkpointHead;
                cp.frameFloor = vm->fcount; /* this claim never crosses frames */
                vm->checkpointHead = &cp;
                if (m_setjmp(cp.jb) != 0) {
                    /* Landed here via m_throw inside the window below.
                     * m_throw already unwound frames/sp to the claimed
                     * handler and left the pending exception on top — the
                     * IteratorStep-abrupt law marks [[done]]=true, so any
                     * pattern abrupt arm that sees this record must skip
                     * the close. Detach my checkpoint and hand the
                     * unwound state to the outer one, which resumes at
                     * the claimed handler's pc (the same machinery as a
                     * throw outside my window) */
                    vm->checkpointHead = cp.next;
                    vm->stack[iAbs] = m_number_value((double)INFINITY);
                    MCheckpoint* outer = vm->checkpointHead;
                    if (!outer) {
                        print_uncaught(vm, vm->stack[vm->sp - 1]);
                        return M_UNDEFINED; /* unreachable */
                    }
                    m_longjmp(outer->jb, 1);
                }
                (void)pop(vm); /* discard the index-protocol stub */
                MValue iterator, nextFn;
                if (!m_for_of_record_get(iterV, &iterator, &nextFn)) {
                    /* a bare iterator could not come from our own mint;
                     * keep the per-step GetMethod as the fallback */
                    iterator = iterV;
                    nextFn = get_prop_key(
                        vm, iterator, m_ptr_value(m_key_ascii("next")));
                    if (!m_is_fn(nextFn))
                        m_throw_named(vm, "TypeError",
                                      "Iterator is not an object with a "
                                      "callable next method (Mikro profile text)");
                }
                MValue res = m_call_value(vm, nextFn, iterator, NULL, 0);
                if (!value_is_object_like(res))
                    m_throw_named(vm, "TypeError",
                                  "Iterator result %s is not an object",
                                  m_str_utf8dup(m_inspect(vm, res)));
                MValue doneV = get_prop_key(
                    vm, res, m_ptr_value(m_key_ascii("done")));
                if (m_truthy(doneV)) {
                    vm->stack[iAbs] = m_number_value((double)INFINITY);
                    push(vm, M_ITER_DONE);
                    vm->checkpointHead = cp.next;
                    break;
                }
                push(vm, get_prop_key(vm, res,
                                      m_ptr_value(m_key_ascii("value"))));
                vm->checkpointHead = cp.next;
                break;
            }

            case OP_ITER_PEEK: {
                if (vm->sp > vm->base && peek(vm, 0) == M_ITER_DONE) {
                    (void)pop(vm);
                    pc = in.a - 1; /* loop's pc++ lands on the target */
                }
                break;
            }

            case OP_ITER_CLOSE: {
                /* the IteratorClose tier: the full quiet
                 * prelude — GetMethod (getters absorbed), the Call —
                 * with the pending completion deciding who wins. b&1:
                 * throw completion (the pending error stands, close's
                 * errors swallowed); b==0: non-throw (close errors
                 * propagate, non-object result TypeErrors — enforced
                 * by the following OP_ITER_CLOSE_END). A promise/value
                 * or the M_ITER_DONE marker rides on the stack. */
                MValue iterV = vm->stack[vm->base + in.a];
                if (iterV == M_UNDEFINED || iterV == M_NULL) {
                    push(vm, M_ITER_DONE); /* / no protocol: nothing to settle */
                    break;
                }
                MValue itObj;
                if (!m_for_of_record_get(iterV, &itObj, NULL))
                    itObj = iterV; /* bare iterator: no record to unwrap */
                push(vm, m_iterator_close(vm, itObj, (int)(in.b & 1u)));
                break;
            }

            case OP_INFER_FN_NAME_TOP: {
                /* spec NamedEvaluation, stack-top twin: an anonymous
                 * function/class/arrow definition whose binding is being
                 * stored takes the binding's name — only if still
                 * nameless. Peeks; the stack is undisturbed */
                MValue v = vm->stack[vm->sp - 1];
                if (!m_is_fn(v)) break;
                MFn* fn = m_as_fn(v);
                if (fn->name && fn->name[0] != '\0') break;
                MValue pooled = vm->unit->pool[in.b];
                if (!m_is_ptr(pooled)) break;      /* pool slot is the MString */
                MString* want = m_as_string(pooled);
                fn->name = m_str_utf8dup(want);
                break;
            }
            case OP_INFER_FN_NAME: {
                /* spec NamedEvaluation: an anonymous function definition
                 * bound to a name takes it — only if still nameless */
                MValue v = local(vm, in.a);
                if (!m_is_fn(v)) break;
                MFn* fn = m_as_fn(v);
                if (fn->name && fn->name[0] != '\0') break;
                MValue pooled = vm->unit->pool[in.b];
                if (!m_is_ptr(pooled)) break;      /* pool slot is the MString */
                MString* want = m_as_string(pooled);
                fn->name = m_str_utf8dup(want);
                break;
            }

            case OP_JMP_IF_DONE: {
                /* mixed-guard conditional jump: reached only from the
                 * destructuring normal-completion close — local holds
                 * +Infinity when the pattern already stepped into done */
                MValue v = local(vm, in.b);
                if (m_is_number(v)) {
                    double d = m_as_double(v);
                    if (isinf(d) && d > 0) pc = in.a - 1; /* pc++ lands on target */
                }
                break;
            }

            case OP_ITER_STEP_UNDEF: {
                /* destructuring: a spent iterator binds undefined,
                 * never the marker (the peek is the only place the
                 * marker would leak into a slot) */
                MValue top = peek(vm, 0);
                if (top == M_ITER_DONE) { (void)pop(vm); push(vm, M_UNDEFINED); }
                break;
            }

            case OP_REQ_OBJ: {
                /* spec RequireObjectCoercible — before any Get on the
                 * source (object binding pattern) */
                MValue src = peek(vm, 0);
                if (src == M_UNDEFINED || src == M_NULL)
                    m_throw_named(vm, "TypeError", "Cannot destructure %s",
                                  src == M_NULL ? "null" : "undefined");
                break;
            }

            case OP_PAT_REST: {
                /* destructuring rest (`[...rest] = src`): push the rest
                 * Array. The source rides the stack arm; the start
                 * position is read from the $i slot (double floor at 0).
                 * Fast ($iter undefined): walk by index with get_index
                 * (strings step by code point); protocol: drain the
                 * live iterator's next() until done — a next() throw
                 * propagates raw and the emitted abrupt tier closes
                 * the iterator with the throw completion. */
                MValue src = pop(vm);
                MValue idxV = local(vm, in.b);
                double idxD = m_is_number(idxV) ? m_as_double(idxV) : 0;
                uint32_t start = 0;
                if (idxD > 0) {
                    if (!isfinite(idxD) || idxD >= 4294967295.0)
                        start = UINT32_MAX;
                    else
                        start = (uint32_t)idxD;
                }
                MArray* rest = m_array_new();
                MValue iterV = local(vm, in.a);
                if (iterV == M_UNDEFINED || iterV == M_NULL) {
                    if (m_is_string(src)) {
                        MString* s = m_as_string(src);
                        uint32_t u = 0;
                        while (u < s->len && u < start)
                            u += m_string_iter_step(s, u);
                        for (uint32_t i = u; i < s->len;) {
                            uint32_t st_ = m_string_iter_step(s, i);
                            m_array_set(rest, rest->len,
                                        m_ptr_value(m_string_units(s->units + i, st_)));
                            i += st_;
                        }
                        push(vm, m_arr_value(rest));
                        break;
                    }
                    /* the virtual exhausted bound for the flat lens:
                     * arrays / typed arrays / buffers / Set / Map carry an
                     * intrinsic length; the arguments cube answers its own;
                     * anything else is [] and never reached (FOR_OPEN
                     * kind-test + protocol mint keep this closed) */
                    double lenD = -1;
                    if (m_is_arr(src)) lenD = (double)m_as_arr(src)->len;
                    else if (m_is_typedarray(src)) lenD = (double)((MTypedArray*)m_as_typedarray(src))->length;
                    else if (m_is_buffer(src)) lenD = (double)((MBuffer*)m_as_buffer(src))->data->len;
                    else if (m_is_set(src)) lenD = (double)((MSet*)m_as_set(src))->len;
                    else if (m_is_map(src)) lenD = (double)((MMap*)m_as_map(src))->len;
                    else if (m_is_obj(src) && ((MObject*)m_as_obj(src))->isArgsCube) {
                        MValue l = get_prop(vm, src, m_key_ascii("length"));
                        lenD = m_is_number(l) ? m_as_double(l) : 0;
                    }
                    uint32_t i = start;
                    if (lenD >= 0 && (double)i < lenD) {
                        for (; (double)i < lenD; i++) {
                            MValue v;
                            if (m_is_arr(src))
                                v = m_array_get(m_as_arr(src), i);
                            else if (m_is_map(src)) {
                                MMap* mp = (MMap*)m_as_map(src);
                                MArray* pair = m_array_new();
                                pair->items[0] = mp->keys[i];
                                pair->items[1] = mp->vals[i];
                                pair->len = 2;
                                v = m_arr_value(pair);
                            } else
                                v = get_index(vm, src, m_number_value((double)i));
                            m_array_set(rest, rest->len, v);
                        }
                    }
                    push(vm, m_arr_value(rest));
                    break;
                }
                /* protocol drain on the live iterator — same IteratorStep-
                 * abrupt law as OP_ITER_ELEM: a throw from the next()
                 * call or the result reads latches [[done]] so the abrupt
                 * tier skips the close */
                MCheckpoint cp;
                cp.next = vm->checkpointHead;
                cp.frameFloor = vm->fcount;
                vm->checkpointHead = &cp;
                if (m_setjmp(cp.jb) != 0) {
                    vm->checkpointHead = cp.next;
                    uint32_t iAbs = vm->base + in.b;
                    if (iAbs < vm->sp)
                        vm->stack[iAbs] = m_number_value((double)INFINITY);
                    MCheckpoint* outer = vm->checkpointHead;
                    if (!outer) {
                        print_uncaught(vm, vm->stack[vm->sp - 1]);
                        return M_UNDEFINED; /* unreachable */
                    }
                    m_longjmp(outer->jb, 1);
                }
                /* the spec's IteratorDestructuringAssignmentEvaluation
                 * consumes the record directly — the NextMethod cached at
                 * GetIterator time; unwrap once, drain with it */
                MValue iterator, nextFn;
                if (!m_for_of_record_get(iterV, &iterator, &nextFn)) {
                    iterator = iterV; /* no record (a foreign mint): the
                                       * per-step fallback */
                    nextFn = get_prop_key(vm, iterator,
                        m_ptr_value(m_key_ascii("next")));
                    if (!m_is_fn(nextFn))
                        m_throw_named(vm, "TypeError",
                                      "Iterator next is not callable (Mikro profile text)");
                }
                for (;;) {
                    MValue res = m_call_value(vm, nextFn, iterator, NULL, 0);
                    if (!value_is_object_like(res))
                        m_throw_named(vm, "TypeError",
                                      "Iterator result %s is not an object",
                                      m_str_utf8dup(m_inspect(vm, res)));
                    if (m_truthy(get_prop_key(vm, res,
                                              m_ptr_value(m_key_ascii("done")))))
                        break;
                    m_array_set(rest, rest->len, get_prop_key(vm, res,
                        m_ptr_value(m_key_ascii("value"))));
                }
                vm->checkpointHead = cp.next;
                push(vm, m_arr_value(rest));
                break;
            }

            case OP_STATIC_KEY_GUARD: {
                MValue k = pop(vm);
                /* the key rides the stack arm to OP_SET_INDEX; run the
                 * throwing spec protocol here (key evaluation order)
                 * and push the coerced key for the store */
                k = m_key_to_string(vm, k);
                push(vm, k);
                MString* ks = m_is_string(k) ? m_as_string(k) : NULL;
                if (ks && m_string_eq_ascii(ks, "prototype"))
                    m_throw_named(vm, "TypeError",
                                  "Classes may not have a static property "
                                  "named 'prototype'");
                break;
            }

            case OP_OBJ_REST: {
                MValue exV = pop(vm);
                MValue src = pop(vm);
                if (src == M_UNDEFINED || src == M_NULL)
                    m_throw_named(vm, "TypeError", "Cannot destructure %s",
                                  src == M_NULL ? "null" : "undefined");
                MArray* exclude = NULL;
                if (m_is_arr(exV)) exclude = m_as_arr(exV);
                MObject* o = m_object_new();
                o->proto = m_object_proto_object(); /*  the
                 * plain-object chain (a destructuring-rest literal is a
                 * plain object like any other) */
                /* merged spec order (integer keys, strings insertion,
                 * symbols); getters run per [[Get]]; only enumerable
                 * own properties copy — spec CopyDataProperties */
                if (m_is_obj(src)) {
                    MObject* s = m_as_obj(src);
                    MEnumCursor ec = {0};
                    MEnumItem it;
                    while (m_enum_next(s, &ec, &it)) {
                        /* engine-internal keys are a string-only
                         * convention; symbol keys spread copy, per spec */
                        if (m_is_string(it.key) &&
                            m_as_string(it.key)->units[0] == 0x01)
                            continue;
                        if (!m_prop_enumerable(s, it.key)) continue;
                        if (m_rest_excluded(exclude, it.key)) continue;
                        m_object_set(o, it.key,
                                     it.acc ? (it.acc->get != M_UNDEFINED
                                                   ? m_call_value(vm, it.acc->get,
                                                                  src, NULL, 0)
                                                   : M_UNDEFINED)
                                            : it.val);
                    }
                } else if (m_is_promise(src)) {
                    MObject* named = m_as_promise(src)->named; /* the carrier */
                    if (named) {
                        MEnumCursor ec = {0};
                        MEnumItem it;
                        while (m_enum_next(named, &ec, &it)) {
                            if (m_is_string(it.key) &&
                                m_as_string(it.key)->units[0] == 0x01)
                                continue;
                            if (!m_prop_enumerable(named, it.key)) continue;
                            if (m_rest_excluded(exclude, it.key)) continue;
                            m_object_set(o, it.key,
                                         it.acc ? (it.acc->get != M_UNDEFINED
                                                       ? m_call_value(vm, it.acc->get,
                                                                      src, NULL, 0)
                                                       : M_UNDEFINED)
                                                : it.val);
                        }
                    }
                } else if (m_is_arr(src) || m_is_string(src)) {
                    uint32_t len = m_is_arr(src)
                        ? m_as_arr(src)->len
                        : (uint32_t)((MString*)m_as_ptr(src))->len;
                    for (uint32_t i = 0; i < len; i++) {
                        MString* k = m_number_string((double)i);
                        if (m_rest_excluded(exclude, m_ptr_value(k))) continue;
                        MValue v = m_is_arr(src)
                            ? m_as_arr(src)->items[i]
                            : m_ptr_value(m_string_units(((MString*)m_as_ptr(src))->units + i, 1));
                        m_object_set(o, m_ptr_value(k), v);
                    }
                } else if (m_is_typedarray(src) || m_is_arraybuffer(src) ||
                                   m_is_dataview(src)) {
                    /* follow-through: indices (typed arrays only)
                     * ascend, then the named layer mints its enumerable keys */
                    if (m_is_typedarray(src)) {
                        MTypedArray* t = m_as_typedarray(src);
                        for (uint32_t i = 0; i < t->length; i++) {
                            MString* k = m_number_string((double)i);
                            if (m_rest_excluded(exclude, m_ptr_value(k))) continue;
                            m_object_set(o, m_ptr_value(k),
                                         m_number_value(m_ta_get(t, i)));
                        }
                    }
                    MObject* named = m_is_typedarray(src)
                        ? m_as_typedarray(src)->named
                        : m_is_arraybuffer(src)
                            ? m_as_arraybuffer(src)->named
                            : m_as_dataview(src)->named;
                    if (named) {
                        MEnumCursor ec = {0};
                        MEnumItem it;
                        while (m_enum_next(named, &ec, &it)) {
                            if (m_is_string(it.key) && m_as_string(it.key)->units[0] == 0x01)
                                continue;
                            if (!m_prop_enumerable(named, it.key)) continue;
                            if (m_rest_excluded(exclude, it.key)) continue;
                            m_object_set(o, it.key,
                                         it.acc
                                             ? (it.acc->get != M_UNDEFINED
                                                    ? m_call_value(vm, it.acc->get,
                                                                   src, NULL, 0)
                                                    : M_UNDEFINED)
                                             : it.val);
                        }
                    }
                }
                push(vm, m_obj_value(o));
                break;
            }

            case OP_OBJ_PUSH_DYN: {
                /* computed property key: [obj, key, value] -> obj */
                MValue val = pop(vm);
                MValue keyV = pop(vm);
                /* spec ToPropertyKey up front — an abrupt key (a
                 * null-proto object, a throwing toString) throws out
                 * of the literal before anything mints */
                if (!m_is_string(keyV) && !m_is_sym(keyV))
                    keyV = m_key_to_string(vm, keyV);
                MValue objV = pop(vm);
                if (!m_is_obj(objV)) m_fatal("corrupt bytecode: OBJ_PUSH_DYN on non-object");
                if (m_is_sym(keyV)) {
                    /* the identity tier: a symbol literal key stores as
                     * the symbol itself, per spec */
                    m_object_set(m_as_obj(objV), keyV, val);
                    /* NamedEvaluation (computed arm): a nameless
                     * fn/arrow value inflects from the key — a symbol key
                     * names it [desc], like node ("[Symbol.iterator]") */
                    if (m_is_fn(val) && m_fn_name(m_as_fn(val))[0] == '\0') {
                        MSymbol* sy = (MSymbol*)m_as_ptr(keyV);
                        char buf[128];
                        if (!sy->desc) {
                            m_as_fn(val)->name = ""; /* node: "" */
                        } else if (snprintf(buf, sizeof buf, "[%s]",
                                            sy->desc) <
                                   (int)sizeof buf) {
                            m_as_fn(val)->name = strdup(buf);
                            if (!m_as_fn(val)->name)
                                m_fatal("out of memory");
                        }
                    }
                    /* literal member [[HomeObject]] = the literal */
                    if (m_is_fn(val) && fn_homekind(vm, m_as_fn(val)) == 1)
                        m_as_fn(val)->home = objV;
                    push(vm, objV);
                    break;
                }
                /* ToPropertyKey is already enforced for the PUSH_DYN
                 * entry below (see the top of the arm); strings and
                 * symbols have passed through by then */
                MString* key = (MString*)m_as_ptr(keyV);
                m_object_set(m_as_obj(objV), m_ptr_value(key), val);
                /* the string-key inflection of the same law */
                if (m_is_fn(val) &&
                    m_fn_name(m_as_fn(val))[0] == '\0' && key->len < 120) {
                    m_as_fn(val)->name = m_str_utf8dup(key);
                    if (!m_as_fn(val)->name) m_fatal("out of memory");
                }
                /* literal member [[HomeObject]] = the literal */
                if (m_is_fn(val) && fn_homekind(vm, m_as_fn(val)) == 1)
                    m_as_fn(val)->home = objV;
                push(vm, objV);
                break;
            }

            case OP_OBJ_SPREAD: {
                /* [dst, src] -> dst; spec CopyDataProperties: objects copy
                 * own props, arrays/strings become index-keyed props, other
                 * primitives contribute nothing (no throw, per spec) */
                MValue src = pop(vm);
                MValue dv = pop(vm);
                if (!m_is_obj(dv)) m_fatal("corrupt bytecode: OBJ_SPREAD on non-object");
                MObject* o = m_as_obj(dv);
                if (m_is_obj(src)) {
                    MObject* s = m_as_obj(src);
                    MEnumCursor ec = {0};
                    MEnumItem it;
                    /* merged creation order; symbols copy too; source
                     * accessors: getters run per spec [[Get]] */
                    while (m_enum_next(s, &ec, &it)) {
                        if (!m_prop_enumerable(s, it.key)) continue;
                        m_object_set(o, it.key,
                                     it.acc ? (it.acc->get != M_UNDEFINED
                                                   ? m_call_value(vm, it.acc->get,
                                                                  src, NULL, 0)
                                                   : M_UNDEFINED)
                                            : it.val);
                    }
                } else if (m_is_arr(src)) {
                    MArray* a = m_as_arr(src);
                    for (uint32_t i = 0; i < a->len; i++) {
                        if (a->items[i] == M_HOLE) continue; /* not own */
                        if (!m_array_index_enumerable(a, i)) continue;
                        MString* k = m_number_string((double)i);
                        m_object_set(o, m_ptr_value(k), a->items[i]);
                    }
                    if (a->named) { /* the named own layer */
                        MEnumCursor ec = {0};
                        MEnumItem it;
                        while (m_enum_next(a->named, &ec, &it)) {
                            if (!m_prop_enumerable(a->named, it.key))
                                continue;
                            m_object_set(o, it.key,
                                         it.acc
                                             ? (it.acc->get != M_UNDEFINED
                                                    ? m_call_value(vm,
                                                                   it.acc->get,
                                                                   src, NULL, 0)
                                                    : M_UNDEFINED)
                                             : it.val);
                        }
                    }
                } else if (m_is_promise(src)) {
                    MObject* named = m_as_promise(src)->named; /* carrier */
                    if (named) {
                        MEnumCursor ec = {0};
                        MEnumItem it;
                        /* merged creation order; symbols copy too;
                         * source accessors: getters run per spec */
                        while (m_enum_next(named, &ec, &it)) {
                            if (!m_prop_enumerable(named, it.key))
                                continue;
                            m_object_set(o, it.key,
                                         it.acc
                                             ? (it.acc->get != M_UNDEFINED
                                                    ? m_call_value(vm,
                                                                   it.acc->get,
                                                                   src, NULL, 0)
                                                    : M_UNDEFINED)
                                             : it.val);
                        }
                    }
                } else if (m_is_typedarray(src) || m_is_arraybuffer(src) ||
                                   m_is_dataview(src)) {
                    /* follow-through: indices (typed arrays only)
                     * ascend, then the named layer mints its enumerable keys */
                    if (m_is_typedarray(src)) {
                        MTypedArray* t = m_as_typedarray(src);
                        for (uint32_t i = 0; i < t->length; i++) {
                            MString* k = m_number_string((double)i);
                            m_object_set(o, m_ptr_value(k),
                                         m_number_value(m_ta_get(t, i)));
                        }
                    }
                    MObject* named = m_is_typedarray(src)
                        ? m_as_typedarray(src)->named
                        : m_is_arraybuffer(src)
                            ? m_as_arraybuffer(src)->named
                            : m_as_dataview(src)->named;
                    if (named) {
                        MEnumCursor ec = {0};
                        MEnumItem it;
                        while (m_enum_next(named, &ec, &it)) {
                            if (m_is_string(it.key) && m_as_string(it.key)->units[0] == 0x01)
                                continue;
                            if (!m_prop_enumerable(named, it.key)) continue;
                            m_object_set(o, it.key,
                                         it.acc
                                             ? (it.acc->get != M_UNDEFINED
                                                    ? m_call_value(vm, it.acc->get,
                                                                   src, NULL, 0)
                                                    : M_UNDEFINED)
                                             : it.val);
                        }
                    }
                } else if (m_is_string(src)) {
                    MString* s = m_as_string(src);
                    for (uint32_t i = 0; i < s->len; i++) {
                        MString* k = m_number_string((double)i);
                        m_object_set(o, m_ptr_value(k),
                                     m_ptr_value(m_string_units(s->units + i, 1)));
                    }
                } /* numbers/booleans/null/undefined: nothing to copy */
                push(vm, dv);
                break;
            }

            case OP_GET_PROP: {
                MValue obj = pop(vm);
                push(vm, get_prop(vm, obj, m_as_string(vm->unit->pool[in.a])));
                break;
            }

            case OP_SET_PROP: {
                MValue val = pop(vm);
                MValue obj = pop(vm);
                set_prop(vm, obj, m_as_string(vm->unit->pool[in.a]), val,
                         (in.b & 1) ? (MP_WRITABLE | MP_CONFIGURABLE) : 0);
                push(vm, val); /* assignment is a value */
                break;
            }


            case OP_INIT_PRIV_FIELD: {
                MValue val = pop(vm);
                MValue objV = pop(vm);
                MString* who = m_as_string(vm->unit->pool[in.b]);
                uint32_t rid = brand_rt(vm, in.a);
                MObject* props = priv_props_own(vm, objV, 1);
                if (!props)
                    m_throw_named(vm, "TypeError",
                                  "Cannot write private member %s to an "
                                  "object whose class did not declare it",
                                  m_str_utf8dup(who));
                MValue kv = m_ptr_value(priv_key(rid));
                MValue* slot = m_object_find(props, kv);
                /* spec PrivateFieldAdd: an existing entry throws — the
                 * derived-ctor this === a reused super-returned object
                 * is the observable case */
                if (slot)
                    m_throw_named(vm, "TypeError",
                        "Cannot initialize %s twice on the same object",
                        m_str_utf8dup(who));
                m_object_set(props, kv, val);
                push(vm, val);
                break;
            }

            case OP_GET_PRIV: {
                MValue objV = peek(vm, 0);
                MString* who = m_as_string(vm->unit->pool[in.b]);
                uint32_t rid = brand_rt(vm, in.a);
                MObject* props = priv_props_own(vm, objV, 0);
                if (props) {
                    MValue kvA = m_ptr_value(priv_key_kind(PRIV_KIND_ACCESSOR, rid));
                    MAccessor* acc = m_object_find_accessor(props, kvA);
                    if (acc) {
                        pop(vm);
                        if (acc->get == M_UNDEFINED)
                            m_throw_named(vm, "TypeError",
                                          "private member %s has no getter",
                                          m_str_utf8dup(who));
                        push(vm, m_call_value(vm, acc->get, objV, NULL, 0));
                        break;
                    }
                    int found = 0;
                    for (uint32_t k = 1; k <= 2; k++) {
                        MValue kv = m_ptr_value(priv_key_kind(k, rid));
                        MValue* slot = m_object_find(props, kv);
                        if (slot) { MValue v = *slot; pop(vm); push(vm, v); found = 1; break; }
                    }
                    if (found) break;
                }
                m_throw_named(vm, "TypeError",
                              "Cannot read private member %s from an object "
                              "whose class did not declare it",
                              m_str_utf8dup(who));
            }

            case OP_SET_PRIV: {
                MValue val = pop(vm);
                MValue objV = peek(vm, 0);
                MString* who = m_as_string(vm->unit->pool[in.b]);
                uint32_t rid = brand_rt(vm, in.a);
                MObject* props = priv_props_own(vm, objV, 0);
                if (props) {
                    MValue kvA = m_ptr_value(priv_key_kind(PRIV_KIND_ACCESSOR, rid));
                    MAccessor* acc = m_object_find_accessor(props, kvA);
                    if (acc) {
                        pop(vm); /* receiver */
                        if (acc->set == M_UNDEFINED)
                            m_throw_named(vm, "TypeError",
                                          "private member %s has no setter",
                                          m_str_utf8dup(who));
                        MValue args[1] = {val};
                        (void)m_call_value(vm, acc->set, objV, args, 1);
                        push(vm, val);
                        break;
                    }
                    MValue kvF = m_ptr_value(priv_key_kind(PRIV_KIND_FIELD, rid));
                    MValue* slot = m_object_find(props, kvF);
                    if (slot) { *slot = val; pop(vm); push(vm, val); break; }
                    MValue kvM = m_ptr_value(priv_key_kind(PRIV_KIND_METHOD, rid));
                    if (m_object_find(props, kvM) != NULL)
                        m_throw_named(vm, "TypeError",
                                      "Cannot write private member %s to an object "
                                      "whose private name is a method",
                                      m_str_utf8dup(who));
                    /* the slot must already exist (the class installed
                     * it at construction) — never create outside it,
                     * or the brand check would silently pass on
                     * foreign objects */
                }
                m_throw_named(vm, "TypeError",
                              "Cannot write private member %s to an object "
                              "whose class did not declare it",
                              m_str_utf8dup(who));
            }

            case OP_PRIV_IN: {
                MValue objV = pop(vm);
                if (!m_is_obj(objV) && !m_is_fn(objV)) {
                    MValue nameV = vm->unit->pool[in.b];
                    MString* who = m_as_string(nameV);
                    MString* shown = m_value_string(objV);
                    m_throw_named(vm, "TypeError",
                                  "Cannot use 'in' operator to search for "
                                  "'%s' in %s",
                                  m_str_utf8dup(who),
                                  shown ? m_str_utf8dup(shown) : "an object");
                }
                push(vm, priv_has_own(vm, objV, in.a) ? M_TRUE : M_FALSE);
                break;
            }

            case OP_INIT_PRIV_METHOD: {
                MValue val = pop(vm);
                MValue objV = pop(vm);
                MObject* props = priv_props_own(vm, objV, 1);
                if (!props)
                    m_fatal("corrupt class mint (OP_INIT_PRIV_METHOD)");
                MValue kv = m_ptr_value(priv_key_kind(PRIV_KIND_METHOD, brand_rt(vm, in.a)));
                MValue* slot = m_object_find(props, kv);
                if (slot) *slot = val;
                else m_object_set(props, kv, val);
                push(vm, val);
                break;
            }

            case OP_INIT_PRIV_ACCESSOR: {
                MValue setv = pop(vm);
                MValue getv = pop(vm);
                MValue objV = pop(vm);
                MObject* props = priv_props_own(vm, objV, 1);
                if (!props)
                    m_throw_named(vm, "TypeError",
                                  "Cannot install private member %s on this "
                                  "receiver (profile law: class instances "
                                  "carry private slots)",
                                  m_str_utf8dup(m_as_string(
                                      vm->unit->pool[in.b])));
                MValue kv = m_ptr_value(priv_key_kind(PRIV_KIND_ACCESSOR,
                                                      brand_rt(vm, in.a)));
                /* merge halves (spec replace semantics per install; an
                 * M_UNDEFINED side keeps the existing half) */
                MAccessor* acc = m_object_find_accessor(props, kv);
                MValue gv = getv == M_UNDEFINED ? (acc ? acc->get : M_UNDEFINED) : getv;
                MValue sv = setv == M_UNDEFINED ? (acc ? acc->set : M_UNDEFINED) : setv;
                m_object_set_accessor_attrs(props, kv, gv, sv,
                                            MP_CONFIGURABLE);
                break;
            }

            case OP_SET_CLASS_PRIV: {
                MValue closure = pop(vm);
                MValue cls = peek(vm, 0);
                if (!m_is_fn(cls))
                    m_fatal("corrupt class mint (OP_SET_CLASS_PRIV)");
                if (in.a >= 64) m_fatal("too many private functions");
                FnProp* p = m_fnprops_attach(vm, m_as_fn(cls));
                p->privClosures[in.a] = closure;
                p->privIds[in.a] = in.b;
                if (in.a + 1 > p->privCount) p->privCount = in.a + 1;
                break;
            }

            case OP_INIT_PRIV_FN: {
                MValue thisV = pop(vm);
                FnProp* p = vm->fn ? fnprops_find(vm->fn) : NULL;
                MValue closure = (p && in.a < p->privCount)
                    ? p->privClosures[in.a] : M_UNDEFINED;
                if (!m_is_fn(closure))
                    m_fatal("corrupt class ctor (OP_INIT_PRIV_FN)");
                MObject* props = priv_props_own(vm, thisV, 0);
                if (!props)
                    m_throw_named(vm, "TypeError",
                                  "Cannot install private member on this "
                                  "receiver (profile law: class instances "
                                  "carry private slots)");
                uint32_t frt = brand_rt(vm, p->privIds[in.a]);
                MValue kv = in.b == 0
                    ? m_ptr_value(priv_key_kind(PRIV_KIND_METHOD, frt))
                    : m_ptr_value(priv_key_kind(PRIV_KIND_ACCESSOR, frt));
                if (in.b == 0) {
                    /* private method: hidden data slot — an existing
                     * entry is a double install (spec
                     * PrivateMethodOrAccessorAdd): throw */
                    MValue* slot = m_object_find(props, kv);
                    if (slot) {
                        const char* cn = (vm->fn && vm->fn->name &&
                                          vm->fn->name[0]) ? vm->fn->name : "";
                        m_throw_named(vm, "TypeError",
                            cn[0]
                                ? "Cannot initialize private methods of class %s twice on the same object"
                                : "Cannot initialize private methods twice on the same object",
                            cn);
                    } else {
                        m_object_set(props, kv, closure);
                    }
                } else {
                    /* accessor half: keep the other half — merging into an
                     * entry whose same half is already installed is a
                     * double install (spec) and throws */
                    MAccessor* acc = m_object_find_accessor(props, kv);
                    if (in.b == 1 && acc && acc->get != M_UNDEFINED) {
                        const char* cn = (vm->fn && vm->fn->name &&
                                          vm->fn->name[0]) ? vm->fn->name : "";
                        m_throw_named(vm, "TypeError",
                            cn[0]
                                ? "Cannot initialize private methods of class %s twice on the same object"
                                : "Cannot initialize private methods twice on the same object",
                            cn);
                    }
                    if (in.b == 2 && acc && acc->set != M_UNDEFINED) {
                        const char* cn = (vm->fn && vm->fn->name &&
                                          vm->fn->name[0]) ? vm->fn->name : "";
                        m_throw_named(vm, "TypeError",
                            cn[0]
                                ? "Cannot initialize private methods of class %s twice on the same object"
                                : "Cannot initialize private methods twice on the same object",
                            cn);
                    }
                    MValue gv = in.b == 1 ? closure : (acc ? acc->get : M_UNDEFINED);
                    MValue sv = in.b == 2 ? closure : (acc ? acc->set : M_UNDEFINED);
                    m_object_set_accessor_attrs(props, kv, gv, sv,
                                                MP_CONFIGURABLE);
                }
                break;
            }

            case OP_INC_PRIV:
            case OP_INC_PRIV_NEW: {
                int isNew = in.op == OP_INC_PRIV_NEW;
                int dec = (in.b & 0x80000000u) != 0;
                MValue objV = pop(vm);
                MString* who = m_as_string(vm->unit->pool[in.b & 0x7fffffffu]);
                MObject* props = priv_props_own(vm, objV, 0);
                if (props) {
                    MValue kv = m_ptr_value(priv_key(brand_rt(vm, in.a)));
                    MValue* slot = m_object_find(props, kv);
                    if (slot) {
                        double old = m_to_number_value(vm, *slot);
                        double d = old + (dec ? -1.0 : 1.0);
                        *slot = m_number_value(d);
                        push(vm, isNew ? *slot : m_number_value(old));
                        break;
                    }
                }
                m_throw_named(vm, "TypeError",
                              "Cannot read private member %s from an object "
                              "whose class did not declare it",
                              m_str_utf8dup(who));
            }

            case OP_INIT_FIELD: {
                MValue val = pop(vm);
                MValue obj = pop(vm);
                MString* nm = m_as_string(vm->unit->pool[in.a]);
                if (m_is_obj(obj)) {
                    /* class fields define, never assign (spec CreateData
                     * Property: enumerable, writable, configurable) */
                    MObject* oo = m_as_obj(obj);
                    MValue kv = m_ptr_value(nm);
                    MValue* slot = m_object_find(oo, kv);
                    if (slot) *slot = val; /* own slot rides its attrs */
                    else if (!oo->extensible)
                        /* spec [[DefineOwnProperty]] with the field
                         * descriptor on a non-extensible receiver
                         * without the property: TypeError
                         * (CreateDataPropertyOrThrow) */
                        m_throw_named(vm, "TypeError",
                                      "Cannot define property %s, "
                                      "object is not extensible",
                                      m_str_utf8dup(nm));
                    else m_object_set(oo, kv, val);
                } else {
                    set_prop(vm, obj, nm, val, 0);
                }
                push(vm, val);
                break;
            }

            case OP_DELETE_PROP: {
                MValue obj = pop(vm);
                push(vm, delete_prop(vm, obj,
                                     m_as_string(vm->unit->pool[in.a])));
                break;
            }

            case OP_IMPORT_META: {
                if (!m_is_obj(vm->importMeta)) {
                    const char* s1 = m_script_arg(1);
                    char buf[8192];
                    int n = snprintf(buf, sizeof buf, "file://%s", s1 ? s1 : "");
                    if (n < 0) n = 0;
                    if ((size_t)n >= sizeof buf) n = (int)sizeof buf - 1;
                    MObject* meta = m_object_new();
                    m_object_set(meta, m_ptr_value(m_key_ascii("url")),
                                 m_ptr_value(m_string_new(buf, (uint32_t)n)));
                    vm->importMeta = m_obj_value(meta);
                }
                push(vm, vm->importMeta);
                break;
            }

            case OP_DELETE_INDEX: {
                MValue key = pop(vm);
                MValue obj = pop(vm);
                push(vm, delete_index_slot(vm, obj, key));
                break;
            }

            case OP_GET_INDEX: {
                MValue key = pop(vm);
                MValue obj = pop(vm);
                push(vm, get_index(vm, obj, key));
                break;
            }

            case OP_GET_INDEX_KEEPKEY: {
                MValue key = pop(vm);
                MValue obj = pop(vm);
                MValue ks = M_UNDEFINED;
                MValue v = get_index_keepkey(vm, obj, key, &ks);
                push(vm, obj);
                push(vm, ks);
                push(vm, v);
                break;
            }

            case OP_SET_INDEX: {
                MValue val = pop(vm);
                MValue key = pop(vm);
                MValue obj = pop(vm);
                set_index_attrs(vm, obj, key, val,
                                (in.b & 1) ? (MP_WRITABLE | MP_CONFIGURABLE) : 0);
                /* spec SetFunctionName (class static computed member
                 * definitions): a nameless shorthand-method closure
                 * minted by the class mint takes the key — V8 bracket
                 * form for symbols, the bare text otherwise */
                if (in.b & 1 && m_is_fn(val) &&
                    ((m_as_fn(val)->idx & MFN_NATIVE) == 0) && vm->root &&
                    m_as_fn(val)->idx < vm->root->functionsCount) {
                    MFn* vf = m_as_fn(val);
                    FnDef* vd = &vm->root->functions[vf->idx];
                    if (vd && vd->isMethod && m_fn_name(vf)[0] == '\0') {
                        if (m_is_sym(key)) {
                            MSymbol* sy = m_as_sym(key);
                            if (!sy->desc) {
                                /* node: undescribed symbols brand bare "" */
                                char* nb = malloc(1);
                                if (!nb) m_fatal("out of memory");
                                nb[0] = '\0';
                                vf->name = nb;
                            } else {
                                size_t dn = strlen(sy->desc);
                                char* nb = malloc(dn + 3);
                                if (!nb) m_fatal("out of memory");
                                snprintf(nb, dn + 3, "[%s]", sy->desc);
                                vf->name = nb;
                            }
                        } else if (m_is_string(key)) {
                            char* nb = m_str_utf8dup((MString*)m_as_ptr(key));
                            if (!nb) m_fatal("out of memory");
                            vf->name = nb;
                        }
                    }
                }
                push(vm, val);
                break;
            }

            case OP_GET_THIS:
                /* derived-ctor frames and their lexical arrows resolve
                 * through the shared cell (an early arrow's super() may
                 * have advanced the binding past any stale register) */
                push(vm, frame_this(vm));
                break;

            case OP_POP:
                pop(vm);
                break;

            case OP_POP_N:
                if (vm->sp < in.a) m_fatal("stack underflow in block exit");
                vm->sp -= in.a;
                break;

            case OP_ADD: {
                MValue b = pop(vm);
                MValue a = pop(vm);
                /* ToPrimitive poison: V8's exact TypeError — implicit
                 * coercion of a symbol throws ("to a string" when the
                 * other operand was a string, "to a number" otherwise) */

                if (m_is_sym(a) || m_is_sym(b)) {
                    int str = m_is_string(a) || m_is_string(b);
                    m_throw_named(vm, "TypeError",
                                  str ? "Cannot convert a Symbol value "
                                        "to a string"
                                      : "Cannot convert a Symbol value "
                                        "to a number");
                }
                push(vm, m_add(vm, a, b));
                break;
            }
            case OP_SUB: {
                MValue b = pop(vm);
                MValue a = pop(vm);
                push(vm, m_sub(vm, a, b));
                break;
            }
            case OP_MUL: {
                MValue b = pop(vm);
                MValue a = pop(vm);
                push(vm, m_mul(vm, a, b));
                break;
            }
            case OP_DIV: {
                MValue b = pop(vm);
                MValue a = pop(vm);
                push(vm, m_div(vm, a, b));
                break;
            }
            case OP_MOD: {
                MValue b = pop(vm);
                MValue a = pop(vm);
                push(vm, m_mod(vm, a, b));
                break;
            }

            case OP_POW: {
                MValue b = pop(vm);
                MValue a = pop(vm);
                push(vm, m_pow(vm, a, b));
                break;
            }
            case OP_NEG:
                push(vm, m_neg(vm, pop(vm)));
                break;

            case OP_TO_NUM:
                push(vm, m_number_value(m_to_number_value(vm, pop(vm))));
                break;

            case OP_TO_PROPKEY:
                push(vm, m_key_to_string(vm, pop(vm)));
                break;
            case OP_TO_STRING:
                push(vm, m_vm_to_string(vm, pop(vm)));
                break;

            case OP_POP_BELOW: {
                /* remove the `a` values directly beneath the TOS value:
                 * stack […, x1..xn, v] -> […, v] — everything below the
                 * window stays untouched */
                uint32_t n = in.a;
                MValue v = vm->stack[vm->sp - 1];
                vm->stack[vm->sp - 1 - n] = v;
                vm->sp -= n;
                break;
            }

            case OP_CONST_ASSIGN_THROW: {
                /* engine-minted class-name binding: PutValue on the
                 * immutable classScope binding throws at runtime */
                MString* nm = m_as_string(vm->unit->pool[in.a]);
                m_throw_named(vm, "TypeError",
                              "Assignment to constant variable '%s'",
                              m_str_utf8dup(nm));
                break; /* unreachable: m_throw_named does not return */
            }

            case OP_FORIN_KEYS: {
                /* the enumeration mint: own integer indices ascending,
                 * then own strings in creation order — merged per chain
                 * level, most-derived first, shadowed keys yielded once */
                push(vm, m_for_in_keys(vm, local(vm, in.a)));
                break;
            }

            case OP_FORIN_HAS: {
                /* live deletion skip: the key vanished from the whole
                 * chain — jump straight to the update, body never runs */
                MValue key = pop(vm);
                if (m_has_prop_chain(vm, local(vm, in.a), key)) {
                    push(vm, key);
                    break;
                }
                pc = in.b - 1; /* loop's pc++ lands on the target */
                break;
            }

            case OP_BAND: {
                MValue b = pop(vm);
                MValue a = pop(vm);
                push(vm, m_band(vm, a, b));
                break;
            }
            case OP_BOR: {
                MValue b = pop(vm);
                MValue a = pop(vm);
                push(vm, m_bor(vm, a, b));
                break;
            }
            case OP_BXOR: {
                MValue b = pop(vm);
                MValue a = pop(vm);
                push(vm, m_bxor(vm, a, b));
                break;
            }
            case OP_BNOT:
                push(vm, m_bnot(vm, pop(vm)));
                break;
            case OP_SHL: {
                MValue b = pop(vm);
                MValue a = pop(vm);
                push(vm, m_shl(vm, a, b));
                break;
            }
            case OP_SHR: {
                MValue b = pop(vm);
                MValue a = pop(vm);
                push(vm, m_shr(vm, a, b));
                break;
            }
            case OP_USHR: {
                MValue b = pop(vm);
                MValue a = pop(vm);
                push(vm, m_ushr(vm, a, b));
                break;
            }

            case OP_NOT:
                push_bool(vm, !m_truthy(pop(vm)));
                break;

            case OP_LOOSE_EQ: {
                MValue b = pop(vm);
                MValue a = pop(vm);
                push_bool(vm, m_loose_eq(vm, a, b));
                break;
            }
            case OP_STRICT_EQ: {
                MValue b = pop(vm);
                MValue a = pop(vm);
                push_bool(vm, m_strict_eq(a, b));
                break;
            }
            case OP_LT: {
                MValue b = pop(vm);
                MValue a = pop(vm);
                push_bool(vm, m_lt(vm, a, b));
                break;
            }
            case OP_GT: {
                MValue b = pop(vm);
                MValue a = pop(vm);
                push_bool(vm, m_gt(vm, a, b));
                break;
            }
            case OP_LE: {
                MValue b = pop(vm);
                MValue a = pop(vm);
                push_bool(vm, m_le(vm, a, b));
                break;
            }
            case OP_GE: {
                MValue b = pop(vm);
                MValue a = pop(vm);
                push_bool(vm, m_ge(vm, a, b));
                break;
            }

            case OP_GET_LOCAL:
                push(vm, local(vm, in.a));
                break;

            /* — the TDZ law: a reference to a binding whose
             * initializer hasn't run yet throws the spec's ReferenceError.
             * a = slot, b = pool(name) for the message text. */
            case OP_TDZ_LOCAL: {
                uint32_t slot = in.a;
                uint32_t abs = vm->base + slot;
                if (abs >= vm->sp)
                    m_fatal("corrupt bytecode: tdz slot out of range");
                MValue cur = vm->stack[abs];
                Frame* fr = &vm->frames[vm->fcount - 1];
                /* a parameter not yet bound (paramBound tracks the
                 * textual steps), or a lexical still holding the
                 * M_UNINITIALIZED seed — either way the ReferenceError */
                int paramUnbound = 0;
                if (vm->fn) {
                    FnDef* def = is_native_call(vm->fn)
                        ? NULL
                        : &vm->root->functions[vm->fn->idx];
                    if (def)
                        paramUnbound = slot < def->nparams &&
                                       fr->paramBound <= slot;
                }
                if (paramUnbound || m_is_uninitialized(cur)) {
                    MValue nv = vm->unit->pool[in.b];
                    m_throw_named(vm, "ReferenceError",
                                  "Cannot access '%s' before initialization",
                                  m_str_utf8dup(m_as_string(nv)));
                }
                push(vm, cur);
                break;
            }

            /* the parameter binding step: paramBound = a + 1 */
            case OP_PARAM_BIND: {
                Frame* fr = &vm->frames[vm->fcount - 1];
                fr->paramBound = in.a + 1;
                break;
            }

            case OP_SET_LOCAL: {
                uint32_t abs = vm->base + in.a;
                if (abs >= vm->sp) m_fatal("corrupt bytecode: local slot out of range");
                vm->stack[abs] = vm->stack[vm->sp - 1]; /* top stays: value */
                break;
            }

            case OP_SELF_LOCAL: {
                /* the named fn expression's body-scoped
                 * self-binding — locals[a] = the frame's own closure */
                uint32_t abs = vm->base + in.a;
                if (abs >= vm->sp)
                    m_fatal("corrupt bytecode: local slot out of range");
                if (!vm->fn)
                    m_fatal("corrupt bytecode: SELF_LOCAL outside function");
                vm->stack[abs] = m_fn_value(vm->fn);
                break;
            }

            case OP_GET_UPVALUE: {
                if (!vm->fn) m_fatal("corrupt bytecode: upvalue outside function");
                MValue uv = upvalue_get(vm, vm->fn->up[in.a]);
                /* a closure captured a lexical whose initializer hasn't
                 * run yet — the spec's TDZ ReferenceError */
                if (m_is_uninitialized(uv))
                    m_throw_named(vm, "ReferenceError",
                                  "Cannot access '%s' before initialization",
                                  fn_up_name(vm, vm->fn, in.a));
                push(vm, uv);
                break;
            }

            case OP_SET_UPVALUE: {
                if (!vm->fn) m_fatal("corrupt bytecode: upvalue outside function");
                MValue cuv = upvalue_get(vm, vm->fn->up[in.a]);
                if (m_is_uninitialized(cuv))
                    m_throw_named(vm, "ReferenceError",
                                  "Cannot access '%s' before initialization",
                                  fn_up_name(vm, vm->fn, in.a));
                upvalue_set(vm, vm->fn->up[in.a], vm->stack[vm->sp - 1]);
                break;
            }

            case OP_DUP: {
                MValue top = peek(vm, 0);
                push(vm, top);
                break;
            }

            case OP_DUP2: {
                if (vm->sp < 2) m_fatal("stack underflow in dup2");
                push(vm, peek(vm, 1));
                push(vm, peek(vm, 1));
                break;
            }

            case OP_IS_UNDEF:
                push_bool(vm, pop(vm) == M_UNDEFINED);
                break;

            case OP_CLOSE_SLOTS:
                close_upvalues(vm, vm->base + in.a); /* iteration boundary */
                break;

            case OP_SWAP: {
                if (vm->sp < 2) m_fatal("stack underflow in swap");
                MValue t = vm->stack[vm->sp - 1];
                vm->stack[vm->sp - 1] = vm->stack[vm->sp - 2];
                vm->stack[vm->sp - 2] = t;
                break;
            }

            case OP_INC_PROP: {
                /* postfix member inc/dec: value is the old one, per spec */
                MValue obj = pop(vm);
                MString* name = m_as_string(vm->unit->pool[in.a]);
                MValue old = get_prop(vm, obj, name);
                double d = m_to_number_value(vm, old) + (in.b ? -1.0 : 1.0);
                set_prop(vm, obj, name, m_number_value(d), 0);
                /* spec 13.4.4: the expression value is ToNumber(old) */
                push(vm, m_number_value(m_to_number_value(vm, old)));
                break;
            }

            case OP_INC_INDEX: {
                MValue key = pop(vm);
                MValue obj = pop(vm);
                MValue old = get_index(vm, obj, key);
                double d = m_to_number_value(vm, old) + (in.a ? -1.0 : 1.0);
                set_index(vm, obj, key, m_number_value(d));
                /* spec 13.4.4: the expression value is ToNumber(old) */
                push(vm, m_number_value(m_to_number_value(vm, old)));
                break;
            }

            case OP_INC_PROP_NEW: {
                /* prefix member update: the expression value is the new
                 * one, per spec (--o.x evaluates to x-1) */
                MValue obj = pop(vm);
                MString* name = m_as_string(vm->unit->pool[in.a]);
                MValue old = get_prop(vm, obj, name);
                double d = m_to_number_value(vm, old) + (in.b ? -1.0 : 1.0);
                set_prop(vm, obj, name, m_number_value(d), 0);
                push(vm, m_number_value(d));
                break;
            }

            case OP_INC_INDEX_NEW: {
                MValue key = pop(vm);
                MValue obj = pop(vm);
                MValue old = get_index(vm, obj, key);
                double d = m_to_number_value(vm, old) + (in.a ? -1.0 : 1.0);
                set_index(vm, obj, key, m_number_value(d));
                push(vm, m_number_value(d));
                break;
            }

            case OP_TYPEOF: {
                MValue v = pop(vm);
                const char* name;
                if (m_is_string(v)) name = "string";
                else if (m_is_number(v)) name = "number";
                else if (m_is_fn(v)) name = "function";
                else if (m_is_sym(v)) name = "symbol";
                else if (m_is_obj(v) || m_is_arr(v) || m_is_set(v) || m_is_map(v) ||
                         m_is_buffer(v) || m_is_promise(v) ||
                         m_is_hash(v) || m_is_typedarray(v) ||
                         m_is_arraybuffer(v) || m_is_dataview(v))
                    name = "object";
                else if (v == M_UNDEFINED) name = "undefined";
                else if (v == M_NULL) name = "object"; /* per spec */
                else name = "boolean";
                push(vm, m_ptr_value(m_string_new(name, (uint32_t)strlen(name))));
                break;
            }

            case OP_JMP:
                pc = in.a - 1; /* loop's pc++ lands on the target */
                break;

            case OP_JMP_IF_FALSE:
                if (!m_truthy(pop(vm))) pc = in.a - 1;
                break;

            case OP_JMP_IF_TRUE:
                if (m_truthy(pop(vm))) pc = in.a - 1;
                break;

            case OP_IS_NULLISH: {
                {
                    MValue v = pop(vm); /* single pop: || would evaluate the RHS too */
                    push_bool(vm, v == M_UNDEFINED || v == M_NULL);
                }
                break;
            }

            case OP_IN: {
                MValue obj = pop(vm);
                MValue key = pop(vm);
                if (m_is_sym(key)) {
                    /* symbol keys: identity probes over the storage the
                     * slice has — fn side-objects, own + proto props;
                     * arrays and primitives answer false (well-known
                     * faces belong to the excluded protocol tier) */
                    if (m_is_fn(obj)) {
                        FnProp* fp = fnprops_find(m_as_fn(obj));
                        push_bool(vm, fp && fp->props &&
                                  (m_object_find(fp->props, key) ||
                                   m_object_find_accessor(fp->props, key)));
                        break;
                    }
                    if (!m_is_obj(obj) && !m_is_arr(obj) &&
                        !m_is_promise(obj) && !m_is_typedarray(obj) &&
                        !m_is_arraybuffer(obj) && !m_is_dataview(obj) &&
                        !m_is_map(obj) && !m_is_set(obj))
                        m_throw_named(vm, "TypeError",
                                      "Cannot use 'in' operator to search "
                                      "for '%s' in %s", symbol_render(key),
                                      m_str_utf8dup(m_value_string(obj)));
                    int sfound = 0;
                    if (m_is_obj(obj) || m_is_arr(obj) || m_is_promise(obj) ||
                        m_is_typedarray(obj) || m_is_arraybuffer(obj) ||
                        m_is_dataview(obj) || m_is_map(obj) || m_is_set(obj)) {
                        int pd = 0;
                        for (MValue pcur = obj;
                             pcur != M_NULL && pcur != M_UNDEFINED && pd < 64;
                             pd++, pcur = m_next_proto_value(vm, pcur)) {
                            if (m_is_arr(pcur)) {
                                MArray* an0 = m_as_arr(pcur);
                                if (an0->named &&
                                    (m_object_find(an0->named, key) ||
                                     m_object_find_accessor(an0->named, key)))
                                    { sfound = 1; break; }
                                continue; /* arrays chain via their named layer */
                            }
                            MObject* p;
                            if (m_is_promise(pcur)) {
                                MObject* nm = m_as_promise(pcur)->named;
                                if (nm && (m_object_find(nm, key) ||
                                           m_object_find_accessor(nm, key)))
                                    { sfound = 1; break; }
                                continue; /* the carrier owns the own keys */
                            }
                            if (m_is_typedarray(pcur) || m_is_arraybuffer(pcur) ||
                                m_is_dataview(pcur)) {
                                MObject* nm = m_is_typedarray(pcur)
                                    ? m_as_typedarray(pcur)->named
                                    : m_is_arraybuffer(pcur)
                                        ? m_as_arraybuffer(pcur)->named
                                        : m_as_dataview(pcur)->named;
                                if (nm && (m_object_find(nm, key) ||
                                           m_object_find_accessor(nm, key)))
                                    { sfound = 1; break; }
                                continue; /* the named layer owns the own keys */
                            }
                            if (m_is_fn(pcur)) {
                                FnProp* q = fnprops_find(m_as_fn(pcur));
                                if (q && q->props) p = q->props;
                                else continue;
                            } else if (!chain_hop_records(pcur, &p)) continue;
                            if (m_object_find(p, key) ||
                                m_object_find_accessor(p, key)) {
                                sfound = 1;
                                break;
                            }
                        }
                    }
                    push_bool(vm, sfound);
                    break;
                }
                if (m_is_typedarray(obj) || m_is_arraybuffer(obj) ||
                    m_is_dataview(obj)) {
                    /* — OrdinaryHasProperty for views: the
                     * named layer owns, integer indices own, the
                     * intrinsic palette is true via the kind chain,
                     * user patches on the chain are true (kind protos
                     * are ordinary records) */
                    MString* k2 = m_is_string(key) ? m_as_string(key)
                                                   : m_value_string(key);
                    MValue nk2 = m_ptr_value(k2);
                    int tf = 0;
                    MObject* ownNamed = m_is_typedarray(obj)
                        ? m_as_typedarray(obj)->named
                        : m_is_arraybuffer(obj) ? m_as_arraybuffer(obj)->named
                                                : m_as_dataview(obj)->named;
                    if (ownNamed &&
                        (m_object_find(ownNamed, nk2) ||
                         m_object_find_accessor(ownNamed, nk2)))
                        tf = 1;
                    if (!tf && m_is_typedarray(obj)) {
                        uint32_t ix;
                        if (m_key_to_index(nk2, &ix) &&
                            ix < m_as_typedarray(obj)->length) tf = 1;
                    }
                    if (!tf) {
                        if (m_is_typedarray(obj)) {
                            if (name_is(k2, "length") || name_is(k2, "byteLength") ||
                                name_is(k2, "byteOffset") || name_is(k2, "buffer") ||
                                name_is(k2, "BYTES_PER_ELEMENT") ||
                                name_is(k2, "constructor") ||
                                native_in_segment_str(MREG_TYPEDARRAY_SHARED, k2) >= 0) tf = 1;
                        } else if (m_is_arraybuffer(obj)) {
                            if (name_is(k2, "byteLength") ||
                                name_is(k2, "detached") ||
                                name_is(k2, "slice") ||
                                name_is(k2, "constructor")) tf = 1;
                        } else { /* DataView */
                            if (name_is(k2, "byteLength") ||
                                name_is(k2, "byteOffset") ||
                                name_is(k2, "buffer") ||
                                name_is(k2, "constructor") ||
                                native_in_segment_str(MREG_DATAVIEW_METHODS, k2) >= 0) tf = 1;
                        }
                    }
                    if (!tf) { /* the kind chain (user patches) */
                        int pd5 = 0;
                        for (MValue pcur = m_next_proto_value(vm, obj);
                             pcur != M_NULL && pcur != M_UNDEFINED && pd5 < 64;
                             pd5++, pcur = m_next_proto_value(vm, pcur)) {
                            MObject* p;
                            if (m_is_typedarray(pcur) || m_is_arraybuffer(pcur) ||
                                m_is_dataview(pcur)) {
                                MObject* nm = m_is_typedarray(pcur)
                                    ? m_as_typedarray(pcur)->named
                                    : m_is_arraybuffer(pcur)
                                        ? m_as_arraybuffer(pcur)->named
                                        : m_as_dataview(pcur)->named;
                                if (nm && (m_object_find(nm, nk2) ||
                                           m_object_find_accessor(nm, nk2))) tf = 1;
                                if (tf) break;
                                continue;
                            }
                            if (m_is_fn(pcur)) {
                                FnProp* q = fnprops_find(m_as_fn(pcur));
                                p = q && q->props ? q->props : NULL;
                                if (!p) continue;
                            } else if (m_is_obj(pcur)) {
                                p = m_as_obj(pcur);
                            } else continue;
                            if (m_object_find(p, nk2) ||
                                m_object_find_accessor(p, nk2)) { tf = 1; break; }
                        }
                    }
                    push_bool(vm, tf);
                    break;
                }
                if (m_is_fn(obj)) {
                    /* ctor-function receivers: own data/accessor keys in
                     * the fnprops side-object — `"MAX_VALUE" in Number`
                     * (Sputnik in-operator family) */
                    MString* kf = m_is_string(key) ? m_as_string(key)
                                                  : m_value_string(key);
                    FnProp* fp = fnprops_find(m_as_fn(obj));
                    int ff = fp && fp->props &&
                             (m_object_find(fp->props, m_ptr_value(kf)) ||
                              m_object_find_accessor(fp->props, m_ptr_value(kf)));
                    push_bool(vm, ff);
                    break;
                }
                if (!m_is_obj(obj) && !m_is_arr(obj) &&
                    !m_is_promise(obj) && !m_is_typedarray(obj) &&
                    !m_is_arraybuffer(obj) && !m_is_dataview(obj) &&
                    !m_is_map(obj) && !m_is_set(obj)) {
                    MString* kee = m_is_string(key) ? m_as_string(key)
                                                    : m_value_string(key);
                    m_throw_named(vm, "TypeError",
                                  "Cannot use 'in' operator to search for "
                                  "'%s' in %s", m_str_utf8dup(kee),
                                  m_str_utf8dup(m_value_string(obj)));
                }
                MString* k = m_is_string(key) ? m_as_string(key)
                                              : m_value_string(key);
                int found = 0;
                if (m_is_promise(obj)) {
                    MPromise* p = m_as_promise(obj);
                    int own = 0;
                    if (p->named) {
                        MValue nk = m_ptr_value(k);
                        if (m_object_find(p->named, nk) ||
                            m_object_find_accessor(p->named, nk))
                            own = 1;
                    }
                    if (own) {
                        found = 1;
                    } else {
                        int pd4 = 0;
                        for (MValue pcur = m_next_proto_value(vm, obj);
                             pcur != M_NULL && pcur != M_UNDEFINED && pd4 < 64;
                             pd4++, pcur = m_next_proto_value(vm, pcur)) {
                            MObject* p;
                            if (m_is_promise(pcur)) {
                                MObject* nm = m_as_promise(pcur)->named;
                                if (nm && (m_object_find(nm, m_ptr_value(k)) ||
                                           m_object_find_accessor(nm, m_ptr_value(k)))) {
                                    found = 1; break;
                                }
                                continue;
                            }
                            if (m_is_fn(pcur)) {
                                FnProp* q = fnprops_find(m_as_fn(pcur));
                                if (q && q->props) p = q->props;
                                else continue;
                            } else if (m_is_arr(pcur)) {
                                MArray* an0 = m_as_arr(pcur);
                                uint32_t aix2;
                                if (m_key_to_index(m_ptr_value(k), &aix2)) {
                                    if ((an0->idxAttrs &&
                                         (m_object_find(an0->idxAttrs, m_ptr_value(k)) ||
                                          m_object_find_accessor(an0->idxAttrs, m_ptr_value(k)))) ||
                                        m_array_has(an0, aix2)) { found = 1; break; }
                                    continue;
                                }
                                if (an0->named &&
                                    (m_object_find(an0->named, m_ptr_value(k)) ||
                                     m_object_find_accessor(an0->named, m_ptr_value(k)))) {
                                    found = 1; break;
                                }
                                continue;
                            } else if (!chain_hop_records(pcur, &p)) continue;
                            if (m_object_find(p, m_ptr_value(k)) ||
                                m_object_find_accessor(p, m_ptr_value(k))) {
                                found = 1;
                                break;
                            }
                        }
                    }
                } else if (m_is_arr(obj)) {
                    MArray* a = m_as_arr(obj);
                    if (name_is(k, "length")) {
                        found = 1;
                    } else {
                        uint32_t idx;
                        int own = 0;
                        if (m_key_to_index(m_ptr_value(k), &idx)) {
                            if (m_array_has(a, idx)) own = 1;
                            else if (a->idxAttrs) {
                                MAccessor* acc = m_object_find_accessor(
                                    a->idxAttrs, m_ptr_value(k));
                                if (acc) own = 1;
                            }
                        } else if (a->named) {
                            MValue nk = m_ptr_value(k);
                            if (m_object_find(a->named, nk) ||
                                m_object_find_accessor(a->named, nk))
                                own = 1;
                        }
                        if (own) {
                            found = 1; /* holes are absent (`0 in [,,1]`) */
                        } else {
                            /* OrdinaryHasProperty: an absent own index
                             * walks the prototype chain */
                            int pd3 = 0;
                            for (MValue pcur = m_next_proto_value(vm, obj);
                                 pcur != M_NULL && pcur != M_UNDEFINED && pd3 < 64;
                                 pd3++, pcur = m_next_proto_value(vm, pcur)) {
                                MObject* p;
                                if (m_is_fn(pcur)) {
                                    FnProp* q = fnprops_find(m_as_fn(pcur));
                                    if (q && q->props) p = q->props;
                                    else continue;
                                } else if (m_is_arr(pcur)) {
                                    MArray* an1 = m_as_arr(pcur);
                                    uint32_t aix3;
                                    if (m_key_to_index(m_ptr_value(k), &aix3)) {
                                        if ((an1->idxAttrs &&
                                             (m_object_find(an1->idxAttrs, m_ptr_value(k)) ||
                                              m_object_find_accessor(an1->idxAttrs, m_ptr_value(k)))) ||
                                            m_array_has(an1, aix3)) { found = 1; break; }
                                        continue;
                                    }
                                    if (an1->named &&
                                        (m_object_find(an1->named, m_ptr_value(k)) ||
                                         m_object_find_accessor(an1->named, m_ptr_value(k)))) {
                                        found = 1; break;
                                    }
                                    continue;
                                } else if (!chain_hop_records(pcur, &p)) continue;
                                if (m_object_find(p, m_ptr_value(k)) ||
                                    m_object_find_accessor(p, m_ptr_value(k))) {
                                    found = 1;
                                    break;
                                }
                            }
                        }
                    }
                } else {
                    /* HasProperty: own + prototype chain, per spec */
                    int pd2 = 0;
                    for (MValue pcur = obj;
                         pcur != M_NULL && pcur != M_UNDEFINED && pd2 < 64;
                         pd2++, pcur = m_next_proto_value(vm, pcur)) {
                        MObject* p;
                        if (m_is_fn(pcur)) {
                            FnProp* q = fnprops_find(m_as_fn(pcur));
                            if (q && q->props) p = q->props;
                            else continue;
                        } else if (m_is_arr(pcur)) {
                            MArray* an2 = m_as_arr(pcur);
                            uint32_t aix4;
                            if (m_key_to_index(m_ptr_value(k), &aix4)) {
                                if ((an2->idxAttrs &&
                                     (m_object_find(an2->idxAttrs, m_ptr_value(k)) ||
                                      m_object_find_accessor(an2->idxAttrs, m_ptr_value(k)))) ||
                                    m_array_has(an2, aix4)) { found = 1; break; }
                                continue;
                            }
                            if (an2->named &&
                                (m_object_find(an2->named, m_ptr_value(k)) ||
                                 m_object_find_accessor(an2->named, m_ptr_value(k)))) {
                                found = 1; break;
                            }
                            continue;
                        } else if (!chain_hop_records(pcur, &p)) continue;
                        if (m_object_find(p, m_ptr_value(k)) ||
                            m_object_find_accessor(p, m_ptr_value(k))) {
                            found = 1;
                            break;
                        }
                    }
                }
                push_bool(vm, found);
                break;
            }

            /* — emitted fusions —
             * Each arm is the exact operand-for-operand composition of
             * its members' arms above; the compile-end peephole only
             * cuts a pair when no jump or handler lands on the second
             * member, so reaching the fused instruction is equivalent
             * to walking the pair it replaced. */
            case OP_PUSH_CONST_CONST:
                push(vm, vm->unit->pool[in.a]);
                push(vm, vm->unit->pool[in.b]);
                break;

            case OP_PUSH_LOCAL_CONST:
                push(vm, local(vm, in.a));
                push(vm, vm->unit->pool[in.b]);
                break;

            case OP_PUSH_CONST_LOCAL:
                push(vm, vm->unit->pool[in.a]);
                push(vm, local(vm, in.b));
                break;

            case OP_POP_GET_LOCAL:
                pop(vm);
                push(vm, local(vm, in.a));
                break;

            case OP_STORE_LOCAL: {
                uint32_t abs = vm->base + in.a;
                if (abs >= vm->sp) m_fatal("corrupt bytecode: local slot out of range");
                MValue v = vm->stack[vm->sp - 1];
                vm->sp--;
                vm->stack[abs] = v;
                break;
            }

            case OP_THIS_DUP: {
                MValue t = frame_this(vm);
                push(vm, t);
                push(vm, t);
                break;
            }

            case OP_DUP_GET_PROP: {
                MValue obj = peek(vm, 0);
                push(vm, get_prop(vm, obj, m_as_string(vm->unit->pool[in.a])));
                break;
            }

            case OP_GET_PROP_LOCAL: {
                MValue obj = pop(vm);
                push(vm, get_prop(vm, obj, m_as_string(vm->unit->pool[in.a])));
                push(vm, local(vm, in.b));
                break;
            }

            case OP_TMPL_SITE: {
                /* GetTemplateObject (spec 13.2.8.4): the realm is the
                 * process — the registry lives on the root Program; the
                 * mint happens once per site, lazily */
                Program* root = vm->root;
                if (!root || in.a >= root->tmplSiteCount)
                    m_fatal("template site out of range");
                TmplSite* site = &root->tmplSites[in.a];
                if (!m_is_arr(site->cache))
                    site->cache = m_template_mint(vm, site);
                push(vm, site->cache);
                break;
            }

            case OP_HALT:
                if (vm->inTopContinuation) {
                    /* a resumed entry frame ran the
                     * script to its end inside a drain. The enclosing
                     * drain keeps the queue moving, and the vm_run
                     * driver owns the loop, the sweep, and the exit —
                     * running them here would nest m_loop_run inside
                     * itself and sweep before later ticks. The frame
                     * must die with full boundary-return discipline:
                     * cells over its window closed (a closure that
                     * captured a top-level binding would otherwise
                     * dangle open at a dead slot that later resumed
                     * frames overwrite), the caller's registers
                     * restored, the frame popped — the parked corpse
                     * would shift every later resume's floor. */
                    Frame* f = &vm->frames[vm->fcount - 1];
                    close_upvalues(vm, vm->base);
                    vm->unit = f->retUnit;
                    vm->base = f->retBase;
                    vm->fn = f->retFn;
                    vm->thisVal = f->retThis;
                    vm->fcount--;
                    vm->progSuspended = 0;
                    vm->checkpointHead = cp.next;
                    return M_UNDEFINED;
                }
                /* script end: microtasks drain FIFO before the loop's
                 * first poll — the spec's end-of-script boundary, and
                 * the boundary the reactions queued during the run were
                 * promised (then after the trailing sync code) */
                m_jobs_drain(vm);
                /* run the event loop until nothing can fire again (no live
                 * timers, no registered fds — see loop.c). An uncaught
                 * callback exception propagates out as an uncaught
                 * exception. */
                m_loop_run(vm);
                /* loop quiescence: nothing else can consume promises, so
                 * the unhandled-rejection policy settles here — fire the
                 * process event per survivor; no listener means report
                 * and exit non-zero (Node's modern default mode) */
                m_promise_drain_unhandled(vm);
                vm->checkpointHead = cp.next;
                return M_UNDEFINED; /* only the program unit ends in halt */

            case OP_LOAD_MODULE:
                if ((int)in.a >= (int)m_module_count())
                    m_fatal("corrupt bytecode: module index %u", in.a);
                push(vm, m_module_namespace((int)in.a));
                break;

            case OP_IMPORT_BUILTIN: {
                /* the literal-builtin dynamic import arm: a
                 * promise settled with the namespace before the expression
                 * completes — sync-settle unwraps at await, .then runs at
                 * loop quiescence like every settled promise */
                if ((int)in.a >= (int)m_module_count())
                    m_fatal("corrupt bytecode: module index %u", in.a);
                MPromise* p = m_promise_new();
                m_promise_settle(vm, p, 1,
                                 m_module_namespace((int)in.a));
                push(vm, m_promise_value(p));
                break;
            }

            default:
                m_fatal("corrupt bytecode: bad opcode %u at %u", in.op, pc);
        }
    }
}

static MValue exec_impl(VM* vm, uint32_t frameFloor) {
    return exec_impl_at(vm, frameFloor, 0, 0, M_UNDEFINED);
}

/* the reaction carrying the parked entry frame fired (it fired — no GC
 * root needed anymore); or an unrelated reaction fired, in which case
 * the parked root (if any) stays. Only-ever-one parked entry await: a
 * resumed program that awaits again gets a new root in its place. */
void m_vm_note_reaction_fired(struct VM* vm, struct MReaction* r) {
    if (vm->topAwaitRoot == r) vm->topAwaitRoot = NULL;
}

/* property read for the spec PromiseResolve `then` check
 * (the thenable tier) — full get_prop semantics (prototype chain, getters),
 * exported so object.c's absorbed read-then native can reach it */
/* — the spec OrdinaryToPrimitive protocol — hint: 1 number, 2 string, any other (0 'default') —
 * default takes string for Date exotics and symbol wrappers, number
 * otherwise (ES2020 7.1.1.1). Exceptions propagate raw through the
 * exec unwind: an accessor or userland toString/valueOf throwing is
 * the fold's abrupt, the spec-desired outcome. */
int prim_spec_object(MValue v) {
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

static MValue toprim_boot_symbol(VM* vm) {
    static MValue tpSym = M_UNDEFINED; /* static: the per-boot identity */
    if (tpSym == M_UNDEFINED) {
        int gi = host_global_index("Symbol");
        MValue sv = gi >= 0 ? vm->globals[gi] : M_UNDEFINED;
        if (m_is_fn(sv)) {
            FnProp* fp = fnprops_find(m_as_fn(sv));
            if (fp && fp->props)
                tpSym = m_object_get(fp->props,
                    m_ptr_value(m_string_ascii("toPrimitive")));
        }
    }
    return tpSym;
}

static int prim_hint_is_string(VM* vm, MValue v, uint8_t hint) {
    (void)vm;
    if (hint == 2) return 1;       /* string */
    if (hint == 1) return 0;        /* number */
    /* default: Date exotics go string (through Date's own @@toPrimitive;
     * symbol wrappers ride the ordinary number-order — spec 7.1.1.1,
     * node-probed) */
    if (m_is_date(v)) return 1;
    return 0;
}

/* — the throwing ToString (spec 7.1.17) — the serializing sibling of
 * m_vm_to_primitive for the string hint; exceptions propagate raw
 * through the exec unwind, as the spec demands of the serialization
 * tier (an invocation of toString/valueOf that throws rejects the
 * enclosing operation, never a silent NaN). */
MValue m_vm_to_string(VM* vm, MValue v) {
    /* spec ToString: a Symbol throws — the serialization tier never
     * degrades to "Symbol(desc)" (that's the explicit String(s) law,
     * which rides its own arm) */
    if (m_is_sym(v))
        m_throw_named(vm, "TypeError",
                      "Cannot convert a Symbol value to a string");
    MValue prim = m_vm_to_primitive(vm, v, 2 /* string */);
    if (m_is_sym(prim)) /* spec ToString step 2: the protocol answered a Symbol */
        m_throw_named(vm, "TypeError",
                      "Cannot convert a Symbol value to a string");
    return m_ptr_value(m_value_string(prim));
}

/* the OrdinaryToPrimitive folder — spec 7.1.1.1: method order by hint;
 * a non-Object result is returned, an object result falls through;
 * accessors fire through the spec walk; used by the hint-default/number
 * fast paths and by %Date.prototype%[@@toPrimitive] (the face). */
MValue ordinary_to_primitive(VM* vm, MValue v, int isStr) {
    const char* order[2] = { isStr ? "toString" : "valueOf",
                             isStr ? "valueOf" : "toString" };
    for (int i = 0; i < 2; i++) {
        MValue fn = m_vm_get_prop_spec(vm, v, order[i]);
        if (!m_is_fn(fn)) continue;
        MValue result = m_call_value(vm, fn, v, NULL, 0);
        if (!prim_spec_object(result)) return result;
    }
    m_throw_named(vm, "TypeError",
                  "Cannot convert object to primitive value");
}
MValue m_vm_to_primitive(VM* vm, MValue v, uint8_t hint) {
    if (!prim_spec_object(v)) return v;
    /* 1.@@toPrimitive exotic method */
    MValue tp = toprim_boot_symbol(vm);
    if (tp != M_UNDEFINED) {
        MValue exotic = M_UNDEFINED;
        if (m_is_obj(v) || m_is_fn(v)) {
            exotic = get_prop_key(vm, v, tp);
        } else {
            /* containers ride the kind-proto chain */
            exotic = get_prop_key(vm, v, tp);
        }
        if (exotic != M_UNDEFINED && exotic != M_NULL && !m_is_fn(exotic))
            m_throw_named(vm, "TypeError",
                          "@@toPrimitive is not a function"); /* GetMethod */
        if (m_is_fn(exotic)) {
            const char* hintStr = hint == 1 ? "number"
                                : hint == 2 ? "string" : "default";
            MValue args[1] = { m_ptr_value(m_string_new(hintStr,
                                                        (uint32_t)strlen(hintStr))) };
            MValue result = m_call_value(vm, exotic, v, args, 1);
            if (prim_spec_object(result))
                m_throw_named(vm, "TypeError",
                              "Cannot convert object to primitive value");
            return result;
        }
    }
    /* 2. OrdinaryToPrimitive — method order by hint */
    return ordinary_to_primitive(vm, v, prim_hint_is_string(vm, v, hint));
}

/* the spec [[Get]] shape for the OrdinaryToPrimitive folder: the real
 * walk only — the flat-model Object trio (deliberately served
 * everywhere for ordinary reads, in place of mikro's missing
 * Object.prototype object) is not spec [[Get]] output: a null-proto
 * chain answers undefined for toString/valueOf, and the protocol must
 * then throw TypeError, exactly the node face */
MValue m_vm_get_prop_spec(struct VM* vm, MValue obj, const char* name) {
    MString* nm = m_key_ascii(name);
    if (m_is_obj(obj)) {
        MObject* o = m_as_obj(obj);
        for (int depth = 0; o && depth < 64; o = o->proto, depth++) {
            MAccessor* acc = m_object_find_accessor(o, m_ptr_value(nm));
            if (acc) {
                if (acc->get == M_UNDEFINED) return M_UNDEFINED;
                return m_call_value(vm, acc->get, obj, NULL, 0);
            }
            MValue* slot = m_object_find(o, m_ptr_value(nm));
            if (slot) return *slot;
        }
        return M_UNDEFINED; /* / no toString/valueOf anywhere: the folder throws */
    }
    /* functions and containers: their own faces + chains (no flat
     * trio to leak) — run the full resolution */
    return get_prop(vm, obj, nm);
}
MValue m_vm_get_prop(struct VM* vm, MValue obj, const char* name) {
    return get_prop(vm, obj, m_key_ascii(name));
}
/* the spec Set (strict universe — every failure is a TypeError, exactly
 * like mikro's bytecode Set path). Exported for the native tiers: the
 * matchAll machinery Sets the matcher's lastIndex through the same law
 * (accessor pairs fire, read-only throws) rather than a raw store. */
void m_vm_set_prop(struct VM* vm, MValue obj, const char* name, MValue val) {
    set_prop(vm, obj, m_key_ascii(name), val, 0);
}
/* the MValue-key twins (the JSON replacer/reviver walks: keys are
 * already-built strings — index names, PropertyList coercions, the
 * parser's string tokens — re-encoding through a const char* would
 * mangle non-ASCII units) */
MValue m_vm_get_prop_key(struct VM* vm, MValue obj, MValue key) {
    if (!m_is_string(key)) return M_UNDEFINED;
    return get_prop(vm, obj, m_as_string(key));
}
/* the OrdinaryDelete twin — the reviver walk's val.[[Delete]](P) is
 * not DeletePropertyOrThrow: non-configurable own props fail silently */
MValue m_vm_delete_prop_quiet(MValue obj, MValue key) {
    if (!m_is_obj(obj) || !m_is_string(key)) return M_TRUE;
    MObject* ob = m_as_obj(obj);
    MValue k = m_ptr_value(m_as_string(key));
    if (!m_object_find(ob, k) && !m_object_find_accessor(ob, k))
        return M_TRUE; /* absent: true, per OrdinaryDelete */
    int isAcc;
    uint8_t at = m_object_own_attrs(ob, k, &isAcc);
    if (!(at & MP_CONFIGURABLE)) return M_FALSE;
    m_object_delete(ob, k);
    return M_TRUE;
}


static MValue exec(VM* vm) { return exec_impl(vm, 0); }

/* retPc sentinel for nested calls started by m_call_value: OP_RETURN sees
 * it and unwinds to the C caller instead of an interpreter resume point */
int vm_run(Program* prog) {
    VM vm = {0};
    VM* vmPtr = &vm;
    sVMForKey = vmPtr;
    vm.refBase = M_UNDEFINED;
    vm.refKey = M_UNDEFINED;
    vm.refDepth = 0;
    vm.importMeta = M_UNDEFINED;
    vm.privBrandCounter = 0x10000000u; /* tier (deviations §32) */
    vm.root = prog;
    vm.unit = prog;
    vm.thisVal = M_UNDEFINED; /* es modules: top-level this === undefined */
    init_runtime(&vm);
    /* run the program as a real frame: try/catch at the top level needs a
     * Frame entry for handler bookkeeping (retPc/retSp unused at halt) */
    vm.frames[vm.fcount++] = (Frame){0, 0, 0xFFFFFFFFu, prog, 0, NULL,
                                     M_UNDEFINED, 0, 0, M_UNDEFINED, 0,
                                     NULL, 0, 1, 0, M_UNDEFINED, 0, 0, 0,
                                     NULL, NULL};
    uint32_t progBase = vm.sp;
    exec(&vm);
    if (vm.progSuspended) {
        /* the entry frame parked at a top-level
         * await. Its window is captured in the reaction, the boundary
         * return left it stale on the value stack, so drop it — then the
         * driver owns the script's end sequence: the queue first (an
         * await a microtask can settle resumes the program right there),
         * the loop for timers and io, and the unhandled-rejection sweep.
         * A quiescent machine with the frame still parked is an
         * unsettled top-level await — node's outcome: warn and exit 13.
         * (The never-suspended path never gets here: OP_HALT runs the
         * identical sequence inside exec and returns normally.) */
        vm.sp = progBase;
        m_jobs_drain(&vm);
        m_loop_run(&vm);
        m_promise_drain_unhandled(&vm);
        if (vm.progSuspended) {
            fprintf(stderr, "mikro: Warning: Detected unsettled top-level "
                            "await (Mikro profile)\n");
            exit(13);
        }
    }
    /* top-level program complete (halt already drained the loop and the
     * unhandled-rejection policy): one final safe-point collection —
     * the steady-state collection load carried the loop's post-batch
     * safe points during runtime */
    gc_collect();
    /* process.exitCode — node: the script's end exit code if set.
     * Read it back off the process global; explicit process.exit(n)
     * never reaches here (it exits from inside the native). */
    {
        int gi = host_global_index("process");
        if (gi >= 0 && m_is_obj(vm.globals[gi])) {
            MValue pcode = m_object_get(m_as_obj(vm.globals[gi]),
                m_ptr_value(m_key_ascii("exitCode")));
            if (m_is_number(pcode)) {
                double d = m_as_double(pcode);
                if (!isnan(d) && d >= 0)
                    return (int)llround(d) & 0xFF;
            }
        }
    }
    return 0;
}

/* invoke a function value on a nested interpreter boundary (natives call
 * back into JS through this: map/filter/sort/…) */
MValue m_call_value(VM* vm, MValue fnv, MValue thisv, MValue* argv, uint32_t argc) {
    if (!m_is_fn(fnv)) {
        MString* shown = m_value_string(fnv);
        m_errpos_note("nested-call", 0, vm->fn);
        m_throw_named(vm, "TypeError", "%s is not a function",
                              m_str_utf8dup(shown));
    }

    uint32_t sp0 = vm->sp;
    push(vm, fnv);
    for (uint32_t i = 0; i < argc; i++) push(vm, argv[i]);
    uint32_t rargc = argc;
    MValue thisArg2;
    MFn* raw = m_as_fn(fnv);
    MFn* fn = bound_unwrap(vm, raw, &rargc, &thisArg2);
    /* bound this wins over the call-site receiver (spec) — test the
     * trampoline's boundness, not the unwrapped target's */
    MValue thisArg = raw->boundTarget ? thisArg2 : thisv;
    if (is_native_call(fn)) {
        MValue res = call_native(vm, fn, thisArg, rargc, sp0 + 1);
        vm->sp = sp0;
        return res;
    }

    uint32_t boundaryIdx = vm->fcount; /* the frame about to exist */
    if (!call_function(vm, fn, rargc, sp0 + 1, CALL_BOUNDARY, sp0,
                       thisArg, 0, NULL)) {
        MValue face = vm->stack[sp0]; /*  minted generator face */
        vm->sp = sp0;                 /* drop the staged callee + args */
        return face;
    }
    MValue v = exec_impl(vm, boundaryIdx); /* returns at the boundary's OP_RETURN */
    vm->sp = sp0;        /* drop the callee + args we staged */
    return v;
}

/* — cross-module accessors for the promise machinery (vm.h) — */

void m_native_fn_set_name(MFn* fn, const char* name) {
    fn->name = name; /* static strings — static */
}

MFn* m_native_fn_at(VM* vm, uint32_t idx) {
    return m_native_fn_at_impl(vm, idx);
}

int m_typedarray_kind_of(VM* vm, MValue thisv) {
    (void)vm;
    if (!m_is_fn(thisv)) return -1;
    MFn* f = m_as_fn(thisv);
    if (!(f->idx & MFN_NATIVE)) return -1;
    uint32_t abs = f->idx & ~MFN_NATIVE;
    uint32_t base = sSegOff[MREG_INT8_CTOR];
    if (abs < base) return -1;
    int rel = (int)abs - (int)base;
    return rel < 9 ? rel : -1; /* TA_KIND_COUNT */
}

uint32_t m_registry_offset(int regId, uint32_t i) {
    if (!sSegsInited) m_fatal("registry used before init");
    return sSegOff[(MRegId)regId] + i;
}

/* m_vm_executing_promise does not exist: the ctor binds the
 * promise into the resolver trampolines; no register, no accessor */
struct MReaction* m_vm_current_reaction(VM* vm) { return vm->currentReaction; }
void m_vm_set_current_reaction(VM* vm, struct MReaction* r) {
    vm->currentReaction = r;
}

/* Call `handler(arg)` on an absorb boundary: the handler's exception
 * becomes the return value flagged by *threw instead of escaping. */
/* Call `handler(args)` on an absorb boundary: the handler's exception
 * becomes the return value flagged by *threw instead of escaping. Native
 * handlers run inline on a sentinel frame; JS handlers run on a real
 * frame through exec_impl — both shapes share the claim bookkeeping. */
static MValue m_call_absorbing_core(VM* vm, MValue handler, uint32_t argc,
                                    MValue* argv, int* threw) {
    *threw = 0;
    if (!m_is_fn(handler)) {
        MString* shown = m_value_string(handler);
        char buf[160];
        snprintf(buf, sizeof buf, "%s is not a function",
                 m_str_utf8dup(shown));
        *threw = 1;
        return m_error_value(vm, "TypeError", buf);
    }
    MFn* fn = m_as_fn(handler);
    int savedTag = vm->absorbTag;
    vm->absorbTag = 0;
    uint32_t sp0 = vm->sp;
    uint32_t boundaryIdx = vm->fcount;
    /* handler + args staged exactly like a JS call */
    push(vm, handler);
    for (uint32_t i = 0; i < argc; i++) push(vm, argv[i]);
    if (nHandlers >= HANDLERS_MAX)
        m_fatal("too many nested handlers (profile bound)");
    sHandlers[nHandlers++] =
        (MHandler){boundaryIdx, sp0, ABSORB_BOUNDARY};
    if (vm->fcount >= FRAMES_MAX)
        m_fatal("call stack overflow: too deep (profile bound)");

    uint32_t rargc = argc;
    MValue thisArg;
    fn = bound_unwrap(vm, fn, &rargc, &thisArg);
    if (is_native_call(fn)) {
        /* native handlers need no instruction unit; give them the same
         * sentinel frame and checkpoint shape as the JS path so the claim
         * machinery stays uniform */
        MCheckpoint cp;
        cp.next = vm->checkpointHead;
        cp.frameFloor = boundaryIdx;
        vm->checkpointHead = &cp;
        vm->frames[vm->fcount++] =
            (Frame){0, 0, ABSORB_BOUNDARY, vm->unit, vm->base, vm->fn,
                    vm->thisVal, sp0, nHandlers, M_UNDEFINED, sp0, NULL, 0,
                    0, 0, M_UNDEFINED, 0, 0, 0, NULL, NULL};
        if (m_setjmp(cp.jb) != 0) {
            /* absorbed: hand the exception back as av */
            MValue av = vm->stack[vm->sp - 1];
            if (vm->fcount > 0) vm->fcount--;
            vm->absorbTag = 1;
            vm->absorbRequested = 0;
            vm->checkpointHead = cp.next;
            vm->sp = sp0;
            *threw = 1;
            vm->absorbTag = savedTag;
            return av;
        }
        uint32_t base = sp0 + 1; /* args sit right after the callee slot */
        MValue res = call_native(vm, fn, thisArg, rargc, base);
        vm->fcount--;
        nHandlers--; /* the claim handler was armed before the frame */
        vm->checkpointHead = cp.next;
        vm->sp = sp0;
        *threw = vm->absorbTag;
        vm->absorbTag = savedTag;
        return res;
    }

    if (!call_function(vm, fn, rargc, sp0 + 1, ABSORB_BOUNDARY, sp0,
                       thisArg, 0, NULL)) {
        /* the absorbed handler call minted a generator face — a
         * normal value at the handler's slot, nothing escaped */
        vm->sp = sp0;
        *threw = 0;
        vm->absorbTag = savedTag;
        return vm->stack[sp0];
    }
    MValue v = exec_impl(vm, boundaryIdx);
    vm->sp = sp0;
    *threw = vm->absorbTag;
    vm->absorbTag = savedTag;
    return v;
}

MValue m_call_absorbing2(VM* vm, MValue handler, MValue a, MValue b,
                          int* threw) {
    MValue argv[2] = {a, b};
    return m_call_absorbing_core(vm, handler, 2, argv, threw);
}

MValue m_call_absorbing(VM* vm, MValue handler, MValue arg, int* threw) {
    return m_call_absorbing_core(vm, handler, 1, &arg, threw);
}

/* absorbing call with an explicit `this` and zero arguments — the
 * IteratorClose tier's return(): Call(return, iterator, « ») */
MValue m_call_absorbing_this0(VM* vm, MValue handler, MValue thisv,
                              int* threw) {
    *threw = 0;
    if (!m_is_fn(handler)) {
        MString* shown = m_value_string(handler);
        char buf[224];
        snprintf(buf, sizeof buf, "%s is not a function",
                 m_str_utf8dup(shown));
        *threw = 1;
        return m_error_value(vm, "TypeError", buf);
    }
    MValue bound = m_fn_bind(vm, handler, &thisv, 1);
    return m_call_absorbing_core(vm, bound, 0, NULL, threw);
}

/* absorbing call with an explicit `this` and exactly two arguments —
 * the thenable job's `then.call(v, resolve, reject)` (the remainder
 * tier): binds only the this (no spliced args), so arguments.length
 * stays byte-true */
MValue m_call_absorbing_this2(VM* vm, MValue handler, MValue thisv,
                              MValue a, MValue b, int* threw) {
    *threw = 0;
    if (!m_is_fn(handler)) {
        MString* shown = m_value_string(handler);
        char buf[224];
        snprintf(buf, sizeof buf, "%s is not a function",
                 m_str_utf8dup(shown));
        *threw = 1;
        return m_error_value(vm, "TypeError", buf);
    }
    MValue bind1[1];
    bind1[0] = thisv;
    MValue bound = m_fn_bind(vm, handler, bind1, 1);
    MValue argv[2] = { a, b };
    return m_call_absorbing_core(vm, bound, 2, argv, threw);
}

/* absorbing call with an explicit `this` and exactly one argument —
 * the promise combinator's Call(promiseResolve, constructor, « v »)
 * the resolve function must observe this = the constructor
 * (the call-resolve-element rows), one argument, arguments.length 1 */
MValue m_call_absorbing_this1(VM* vm, MValue handler, MValue thisv,
                              MValue a, int* threw) {
    *threw = 0;
    if (!m_is_fn(handler)) {
        MString* shown = m_value_string(handler);
        char buf[224];
        snprintf(buf, sizeof buf, "%s is not a function",
                 m_str_utf8dup(shown));
        *threw = 1;
        return m_error_value(vm, "TypeError", buf);
    }
    MValue bound = m_fn_bind(vm, handler, &thisv, 1);
    MValue argv[1] = { a };
    return m_call_absorbing_va(vm, bound, argv, 1, threw);
}

/* absorbing call with a raw argument vector — Promise.try's
 * fn(...args) */
MValue m_call_absorbing_va(VM* vm, MValue handler, MValue* argv,
                           uint32_t argc, int* threw) {
    return m_call_absorbing_core(vm, handler, argc, argv, threw);
}

/* IsConstructor for native code (the promise-capability tier): the
 * OP_NEW cut list applied to a raw value — bound fns collapse to their
 * target first (spec [[Construct]] of a bound function dispatches on
 * the target's destructibility); arrow and generator functions are not
 * constructors; the Symbol and TypedArray intrinsics are call-only
 * (mikro profile text, copied from OP_NEW verbatim). */
bool m_is_constructor(VM* vm, MValue v) {
    if (!m_is_fn(v)) return false;
    MFn* fn = m_as_fn(v);
    while (fn->boundTarget) fn = fn->boundTarget;
    if (is_native_call(fn)) {
        /* the OP_NEW law verbatim: the call-only globals refuse, the
         * abstract Iterator/TypedArray refuse, %Function.prototype%
         * refuses — and every other native is a constructor iff the
         * boot planted its [[Prototype]] link (the true-ctor marker) */
        if (fn->name && native_is_call_only(fn->name)) return false;
        if (fn->name && strcmp(fn->name, "TypedArray") == 0) return false;
        if (fn->name && strcmp(fn->name, "Iterator") == 0) return false;
        if (vm->fnStratumFP && fn == vm->fnStratumFP) return false;
        FnProp* p = fnprops_find(fn);
        return p && p->proto != NULL;
    }
    FnDef* def = &vm->root->functions[fn->idx];
    if (def->isArrow || def->isGenerator) return false;
    return true;
}

/* spec [[Construct]] for native code (the promise-capability tier):
 * mirrors OP_NEW for the real constructor path — fresh ordinary
 * carriers with the FnProp proto chain (or M_UNINITIALIZED for derived
 * classes), the bound-target collapse OP_NEW performs, the shared
 * native-construct marker, and the absorb boundary so the exception
 * lands in *threw for the caller to route. The two bodies below are
 * deliberately kept textually parallel to OP_NEW: the capability
 * machinery is the OP_NEW path, just entered from native code with an
 * absorb envelope instead of the dispatch loop's. */
MValue m_construct_absorbing(VM* vm, MValue callee, MValue* argv,
                             uint32_t argc, int* threw) {
    *threw = 0;
    if (!m_is_fn(callee)) {
        MString* shown = m_value_string(callee);
        char buf[200];
        snprintf(buf, sizeof buf, "%s is not a constructor",
                 m_str_utf8dup(shown));
        *threw = 1;
        return m_error_value(vm, "TypeError", buf);
    }
    {
        /* the [[Construct]] law for natives (OP_NEW's mirror): the
         * call-only globals, the abstract Iterator/TypedArray and
         * %Function.prototype% refuse; every other native constructs
         * iff the boot planted its [[Prototype]] link */
        MFn* cfn = m_as_fn(callee);
        while (cfn->boundTarget) cfn = cfn->boundTarget;
        if (is_native_call(cfn)) {
            int refuse = 0;
            if (cfn->name && native_is_call_only(cfn->name)) refuse = 1;
            else if (cfn->name && strcmp(cfn->name, "TypedArray") == 0)
                refuse = 1;
            else if (cfn->name && strcmp(cfn->name, "Iterator") == 0)
                refuse = 1;
            else if (vm->fnStratumFP && cfn == vm->fnStratumFP)
                refuse = 1;
            else {
                FnProp* p = fnprops_find(cfn);
                if (!p || !p->proto) refuse = 1;
            }
            if (refuse) {
                MString* shown = m_value_string(callee);
                char buf[224];
                snprintf(buf, sizeof buf, "%s is not a constructor",
                         m_str_utf8dup(shown));
                *threw = 1;
                return m_error_value(vm, "TypeError", buf);
            }
        }
    }
    int savedTag = vm->absorbTag;
    vm->absorbTag = 0;
    uint32_t sp0 = vm->sp;
    uint32_t boundaryIdx = vm->fcount;
    push(vm, callee);
    for (uint32_t i = 0; i < argc; i++) push(vm, argv[i]);
    if (nHandlers >= HANDLERS_MAX)
        m_fatal("too many nested handlers (profile bound)");
    sHandlers[nHandlers++] =
        (MHandler){boundaryIdx, sp0, ABSORB_BOUNDARY};
    if (vm->fcount >= FRAMES_MAX)
        m_fatal("call stack overflow: too deep (profile bound)");
    uint32_t rargc = argc;
    MValue thisArg;
    MFn* fn0 = bound_unwrap(vm, m_as_fn(callee), &rargc, &thisArg);
    (void)thisArg;
    vm->stack[sp0] = m_fn_value(fn0);
    if (is_native_call(fn0)) {
        /* native-call-only intrinsics — the exact OP_NEW refusal law */
        if (fn0->name && strcmp(fn0->name, "Symbol") == 0) {
            nHandlers--;
            vm->sp = sp0;
            vm->absorbTag = savedTag;
            *threw = 1;
            return m_error_value(vm, "TypeError",
                                 "Symbol is not a constructor");
        }
        if (fn0->name && strcmp(fn0->name, "TypedArray") == 0) {
            nHandlers--;
            vm->sp = sp0;
            vm->absorbTag = savedTag;
            *threw = 1;
            return m_error_value(vm, "TypeError",
                                 "Abstract class TypedArray not "
                                 "directly constructable");
        }
        MObject* fresh = m_object_new();
        FnProp* p = fnprops_find(fn0);
        fresh->proto = p ? p->proto : NULL;
        MCheckpoint cp;
        cp.next = vm->checkpointHead;
        cp.frameFloor = boundaryIdx;
        vm->checkpointHead = &cp;
        vm->frames[vm->fcount++] =
            (Frame){0, 0, ABSORB_BOUNDARY, vm->unit, vm->base, vm->fn,
                    vm->thisVal, sp0, nHandlers, M_UNDEFINED, sp0, NULL, 0,
                    0, rargc, M_UNDEFINED, 0, 0, 0, NULL, NULL};
        if (m_setjmp(cp.jb) != 0) {
            MValue av = vm->stack[vm->sp - 1];
            if (vm->fcount > 0) vm->fcount--;
            vm->absorbTag = 1;
            vm->absorbRequested = 0;
            vm->checkpointHead = cp.next;
            vm->sp = sp0;
            *threw = 1;
            vm->absorbTag = savedTag;
            return av;
        }
        vm->nativeConstruct = 1;
        MValue res = call_native(vm, fn0, m_obj_value(fresh), rargc,
                                 sp0 + 1);
        vm->nativeConstruct = 0;
        vm->fcount--;
        nHandlers--;
        vm->checkpointHead = cp.next;
        vm->sp = sp0;
        *threw = vm->absorbTag;
        vm->absorbTag = savedTag;
        return res;
    }
    FnDef* def = &vm->root->functions[fn0->idx];
    if (def->isArrow) {
        nHandlers--;
        vm->sp = sp0;
        vm->absorbTag = savedTag;
        *threw = 1;
        return m_error_value(vm, "TypeError",
                             "arrow functions are not constructors");
    }
    if (def->isGenerator) {
        nHandlers--;
        vm->sp = sp0;
        vm->absorbTag = savedTag;
        *threw = 1;
        return m_error_value(vm, "TypeError",
                             "generator functions are not constructors");
    }
    if (def->isAsync) {
        /* spec: async functions carry no [[Construct]] — the absorb
         * boundary refuses the same as OP_NEW */
        nHandlers--;
        vm->sp = sp0;
        vm->absorbTag = savedTag;
        *threw = 1;
        return m_error_value(vm, "TypeError",
                             "async functions are not constructors");
    }
    FnProp* p = fnprops_find(fn0);
    if (p && (m_is_fn(p->superClass) || p->superClass == M_NULL)) {
        /* derived ctor: super() creates the instance */
        if (!call_function(vm, fn0, rargc, sp0 + 1, ABSORB_BOUNDARY, sp0,
                           M_UNINITIALIZED, 1, fn0)) {
            vm->sp = sp0;
            *threw = 0;
            vm->absorbTag = savedTag;
            return vm->stack[sp0];
        }
        MValue v = exec_impl(vm, boundaryIdx);
        vm->sp = sp0;
        *threw = vm->absorbTag;
        vm->absorbTag = savedTag;
        return v;
    }
    MObject* fresh = m_object_new();
    if (p && p->proto) fresh->proto = p->proto;
    else mint_proto_link(vm, fresh, plain_proto_value(vm, fn0));
    if (!call_function(vm, fn0, rargc, sp0 + 1, ABSORB_BOUNDARY, sp0,
                       m_obj_value(fresh), 1, fn0)) {
        vm->sp = sp0;
        *threw = 0;
        vm->absorbTag = savedTag;
        return vm->stack[sp0];
    }
    MValue v = exec_impl(vm, boundaryIdx);
    vm->sp = sp0;
    *threw = vm->absorbTag;
    vm->absorbTag = savedTag;
    return v;
}
