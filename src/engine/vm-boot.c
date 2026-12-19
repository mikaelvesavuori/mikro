/*
 * vm-boot.c — the boot stratum of the interpreter core, extracted from
 * vm.c: init_runtime (the registry/intrinsic wiring pass — segments,
 * segments' minting order, prototypes, statics plants, the symbol /
 * iterator / typed-array faces) plus the merged native-registry lane
 * (native_entry_fn/name, m_native_fn_at_impl, the segment tables).
 * The singleton state init_runtime writes stays in vm.c — declared
 * extern in vm-internal.h (the one-shot law, docs/internals.md);
 * sNativeFns/sNativeCount/sSeg are private to this file.
 */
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
#include <time.h>
#include <unistd.h>
#include "vm-internal.h" /* Frame/VM + the shared boot/props faces */

/*
 * The registry lane's local forward prototype for native_is_call_only
 * resolves through vm-internal.h (it is defined in vm.c — the
 * call-only name law); prim_spec_object comes from vm.h. The runtime/
 * io faces below are declared locally, exactly as vm.c does it — the
 * engine's layering law: no runtime/io includes, the canonical
 * prototypes live in modules.h / loop.h / eventsource.h.
 */
void m_module_namespaces_init(VM* vm);
uint32_t m_module_count(void);
MValue m_module_namespace(int idx);
/* the io tier's stdin object mint — the composition root links the
 * final binary, so the engine may call into it across the tier seam
 * (the same pattern as the module-namespace externs above) */
MValue m_stdin_object_new(VM* vm);
void m_loop_run(VM* vm);
void m_eventsource_set_tick_value(MValue tickFn);
void m_gc_vm_register(VM* vm); /* vm.c: the GC's single VM root */
/* — natives: one merged index space, one shared MFn value per entry —
 *
 * The registry order (MRegId) is locked: bytecode stores native indexes.
 * Receiver lookups (get_prop on arrays/strings) only search their own
 * segment, so `slice` resolves per-receiver. */

static MFn* sNativeFns[760]; /* the registry capacity bound (vm-boot.c boot check: 760) */
static uint32_t sNativeCount;
uint32_t sSegOff[MREG_COUNT]; /* merged offset per registry id */
typedef struct {
    MRegId id;
    uint32_t end; /* first merged index not in this segment */
} Seg;

static Seg sSeg[MREG_COUNT];
int sSegsInited;

/* resolve one native index to its entry fn. The registry is static and
 * immutable after boot, so this runs exactly once per resident at
 * mint time; the result is cached for the life of the process. */
static NativeFn native_entry_fn(uint32_t idx) {
    for (int id = 0; id < MREG_COUNT; id++) {
        if (idx < sSeg[id].end) {
            uint32_t n;
            const MNativeEntry* t = m_registry_table((MRegId)id, &n);
            uint32_t i = idx - sSegOff[id];
            if (i >= n) m_fatal("corrupt native index %u", idx);
            return t[i].fn;
        }
    }
    m_fatal("corrupt native index %u", idx);
    return NULL; /* unreachable */
}

/* is this function value the registry-installed %RegExp.prototype.exec%
 * (test=0, exec=1, toString=2 in the locked kRegExpMethodsPlanter order)?
 * The RegExpExec honor compares identities this way — a user-supplied exec
 * is never the registry entry, so the compiled-wire path is taken only for
 * the intrinsic. */
int m_fn_is_intrinsic_regexp_exec(struct MFn* f) {
    if (!f) return 0;
    return f->natfn == native_entry_fn(sSegOff[MREG_REGEXP_METHODS] + 1);
}

int m_fn_is_native_resident(struct MFn* f) {
    return f && (f->idx & MFN_NATIVE) && !f->boundTarget;
}

/* the entry's registry name — owned by the static table,
 * borrowed forever; residents are minted once and the name is the
 * fn.toString native's discriminator for the `[native code]` shape */
static const char* native_entry_name(uint32_t idx) {
    for (int id = 0; id < MREG_COUNT; id++) {
        if (idx < sSeg[id].end) {
            uint32_t n;
            const MNativeEntry* t = m_registry_table((MRegId)id, &n);
            uint32_t i = idx - sSegOff[id];
            if (i >= n) m_fatal("corrupt native index %u", idx);
            return t[i].name ? t[i].name : "";
        }
    }
    m_fatal("corrupt native index %u", idx);
    return ""; /* unreachable */
}

MFn* m_native_fn_at_impl(VM* vm, uint32_t idx) {
    (void)vm;
    if (!sSegsInited) m_fatal("corrupt bytecode: natives used before init");
    if (idx >= sNativeCount) m_fatal("corrupt native index %u", idx);
    if (!sNativeFns[idx]) {
        MFn* f = malloc(sizeof(MFn) + sizeof(MUpvalue*));
        if (!f) m_fatal("out of memory");
        /* name resolved lazily by whoever installs the property */
        f->name = "";
        f->idx = MFN_NATIVE | idx;
        f->nUp = 0;
        f->thisv = M_UNDEFINED;
        f->boundTarget = NULL;
        f->boundThis = M_UNDEFINED;
        f->boundArgs = M_UNDEFINED;
        f->level = 0;
        f->lexThis = NULL; /* every field, every mint: the GC's native
            skip-gate and trace_fn both read this on dirtier heaps */
        f->home = M_UNDEFINED; /*  no [[HomeObject]] */
        /* the segment walk runs once per resident, here at mint — the
         * invoke path then calls the stored fn pointer directly and
         * the per-call table location disappears (rung 2) */
        f->natfn = native_entry_fn(idx);
        f->name = native_entry_name(idx); /*  resident name at mint */
        f->srcText = NULL;
        f->srcStart = 0;
        f->srcEnd = 0;
        sNativeFns[idx] = f;
    }
    return sNativeFns[idx];
}

void init_runtime(VM* vm) {
    static int done = 0;
    if (done) return;
    done = 1;
    m_gc_vm_register(vm);
    gc_boot();

    uint32_t off = 0;
    for (int id = 0; id < MREG_COUNT; id++) {
        uint32_t n;
        m_registry_table((MRegId)id, &n);
        sSegOff[id] = off;
        off += n;
    }
    /* the registry's capacity bound: the total resident count must
     * stay below this; internal headroom, not a semantics boundary.
     * 705 -> 760 with the 0.1.7 compat tier (~56 residents). */
    if (off > 760) m_fatal("native registry exceeds the Mikro profile bound");
    sNativeCount = off;

    /* segments (end index per registry id), for receiver property lookup */
    uint32_t acc = 0;
    for (int id = 0; id < MREG_COUNT; id++) {
        uint32_t n;
        m_registry_table((MRegId)id, &n);
        acc += n;
        sSeg[id] = (Seg){(MRegId)id, acc};
    }
    sSegsInited = 1;

    /* the global objects: constants first, then methods from this
     * global's registry segment (stable indexes into the merged space) */
    uint32_t nGlobals;
    const HostGlobal* g = host_globals(&nGlobals);
    /* the typed-array tier adds 11 ctors
     * (ArrayBuffer, DataView, the 9 kinds) — 64 -> 80;
     * AbortSignal + performance take 80 -> 82 */
    if (nGlobals > 82) m_fatal("too many global objects (profile bound)");
    MObject* errorMethods = NULL;
    for (uint32_t i = 0; i < nGlobals; i++) {
        if (g[i].isCtor == 2) {
            /* stand-alone number globals (NaN, Infinity) */
            vm->globals[i] = m_number_value(g[i].consts[0].num);
            continue;
        }
        if (g[i].isCtor) {
            /* the %Function% intrinsic exposed as a global
             * binding — its face is fully planted at the stratum mint
             * (name/length/prototype = %Function.prototype%; call and
             * construct refuse via native_stratum_fn_refused — the
             * Function constructor stays unimplemented by documented
             * absence); instanceof and the chain walks resolve through
             * pF->fnProto; the family ctors keep their refusal too */
            if (strcmp(g[i].name, "Function") == 0) {
                MFn* fFn = m_native_fn_at_impl(vm, sSegOff[MREG_FN_STRATUM] + 1);
                vm->globals[i] = m_fn_value(fFn);
                continue;
            }
            /* the ES2025 Iterator global: an abstract constructor
             * (node: typeof 'function'; new/call both throw "Abstract
             * class Iterator not directly constructable"). Its
             * .prototype is the shared %IteratorPrototype% the
             * iterator-family boot block memoizes (created here on
             * first need); statics: from, concat. No methods segment
             * of its own — the generic ctor path would copy them onto
             * the shared prototype, so this branch owns the plant.
             * The statics loop reads the registry — adding a static
             * there needs no boot change. */
            if (strcmp(g[i].name, "Iterator") == 0) {
                MFn* ifn = m_native_fn_at_impl(vm, sSegOff[MREG_ITERATOR]);
                ifn->name = "Iterator";
                FnProp* p = m_fnprops_attach(vm, ifn);
                MObject* base = iter_base_proto_create(vm);
                p->proto = base;
                p->fnProto = M_NULL; /* mikro ships no Function.prototype */
                MObject* statics = m_object_new();
                uint32_t isn = 0;
                const MNativeEntry* ients =
                    m_registry_table(MREG_ITERATOR_STATICS, &isn);
                for (uint32_t k = 0; k < isn; k++) {
                    MFn* sfn = m_native_fn_at_impl(vm,
                        sSegOff[MREG_ITERATOR_STATICS] + k);
                    sfn->name = ients[k].name;
                    MValue key = m_ptr_value(m_string_ascii(ients[k].name));
                    m_object_set(statics, key, m_fn_value(sfn));
                    m_object_set_attrs(statics, key,
                                       MP_WRITABLE | MP_CONFIGURABLE);
                }
                /* node: Iterator.prototype is non-writable, non-
                 * enumerable, non-configurable */
                MValue protoKey = m_ptr_value(m_string_ascii("prototype"));
                m_object_set(statics, protoKey, m_obj_value(base));
                m_object_set_attrs(statics, protoKey, 0);
                p->props = statics;
                vm->globals[i] = m_fn_value(ifn);
                continue;
            }
            /* the global's value is the native constructor itself; its
             * prototype methods table is (initially) empty, attach one so
             * `new Error(...) instanceof Error` resolves through the chain */
            uint32_t n;
            const MNativeEntry* ents = m_registry_table(g[i].natives, &n);
            if (n != 1) m_fatal("internal: ctor global with %u entries", n);
            MFn* fn = m_native_fn_at_impl(vm, sSegOff[g[i].natives]);
            fn->name = ents[0].name;
            MObject* methods = m_object_new();
            if (strcmp(ents[0].name, "Error") == 0) {
                errorMethods = methods; /* the Error family chains to it */
                /* node's own-key order: constructor, name, message,
                 * toString — planted here so the shared constructor
                 * plant later overwrites in slot */
                m_object_set(methods, m_ptr_value(m_string_ascii("constructor")),
                             m_fn_value(fn));
                m_object_set_attrs(methods,
                                   m_ptr_value(m_string_ascii("constructor")),
                                   MP_WRITABLE | MP_CONFIGURABLE);
                m_object_set(methods, m_ptr_value(m_string_ascii("name")),
                             m_ptr_value(m_string_ascii("Error")));
                m_object_set_attrs(methods,
                                   m_ptr_value(m_string_ascii("name")),
                                   MP_WRITABLE | MP_CONFIGURABLE);
                m_object_set(methods, m_ptr_value(m_string_ascii("message")),
                             m_ptr_value(m_string_ascii("")));
                m_object_set_attrs(methods,
                                   m_ptr_value(m_string_ascii("message")),
                                   MP_WRITABLE | MP_CONFIGURABLE);
                /* the Error family's chain closes on the
                 * canonical Object.prototype (node: e instanceof Error
                 * and instanceof Object; mikro's instanceof needs the
                 * chain — the errors only make instanceof Error today) */
                methods->proto = m_object_proto_object();
                /* Error.prototype.toString — the toString law
                 * every kind inherits (TypeError's proto chains here) */
                uint32_t emn;
                const MNativeEntry* ements =
                    m_registry_table(MREG_ERROR_METHODS, &emn);
                for (uint32_t k = 0; k < emn; k++) {
                    MFn* mfn =
                        m_native_fn_at_impl(vm, sSegOff[MREG_ERROR_METHODS] + k);
                    mfn->name = ements[k].name;
                    m_object_set(methods,
                                 m_ptr_value(m_string_ascii(ements[k].name)),
                                 m_fn_value(mfn));
                    /* spec 17: intrinsic prototype methods are {w,e:false,c} */
                    m_object_set_attrs(methods,
                                 m_ptr_value(m_string_ascii(ements[k].name)),
                                 MP_WRITABLE | MP_CONFIGURABLE);
                }
            } else if (errorMethods && strstr(ents[0].name, "Error")) {
                methods->proto = errorMethods; /* TypeError->Error, … */
                /* node's own-key order: constructor, name, message */
                m_object_set(methods, m_ptr_value(m_string_ascii("constructor")),
                             m_fn_value(fn));
                m_object_set_attrs(methods,
                                   m_ptr_value(m_string_ascii("constructor")),
                                   MP_WRITABLE | MP_CONFIGURABLE);
                size_t el = strlen(ents[0].name);
                m_object_set(methods, m_ptr_value(m_string_ascii("name")),
                             m_ptr_value(m_string_new(ents[0].name,
                                                      (uint32_t)el)));
                m_object_set_attrs(methods,
                                   m_ptr_value(m_string_ascii("name")),
                                   MP_WRITABLE | MP_CONFIGURABLE);
                m_object_set(methods, m_ptr_value(m_string_ascii("message")),
                             m_ptr_value(m_string_ascii("")));
                m_object_set_attrs(methods,
                                   m_ptr_value(m_string_ascii("message")),
                                   MP_WRITABLE | MP_CONFIGURABLE);
            }
            if (strcmp(ents[0].name, "Symbol") == 0) {
                /* prototype methods; `description` is the spec getter —
                 * planted as an accessor pair, accessed never called;
                 * @@toPrimitive is planted symbol-keyed (well-known
                 * identity, thisSymbolValue law) */
                uint32_t mn;
                const MNativeEntry* ments =
                    m_registry_table(MREG_SYMBOL_METHODS, &mn);
                for (uint32_t k = 0; k < mn; k++) {
                    MFn* mfn = m_native_fn_at_impl(vm,
                                                   sSegOff[MREG_SYMBOL_METHODS] + k);
                    mfn->name = ments[k].name;
                    if (strcmp(ments[k].name, "@@toPrimitive") == 0)
                        continue; /* symbol-keyed plant in the well-knowns block */
                    MString* nm = m_string_new(ments[k].name,
                                               (uint32_t)strlen(ments[k].name));
                    /* spec 17: intrinsic prototype methods {w,e:false,c} */
                    if (strcmp(ments[k].name, "description") == 0)
                        m_object_set_accessor_attrs(methods, m_ptr_value(nm),
                                              m_fn_value(mfn), M_UNDEFINED,
                                              MP_CONFIGURABLE);
                    else {
                        m_object_set(methods, m_ptr_value(nm), m_fn_value(mfn));
                        m_object_set_attrs(methods, m_ptr_value(nm),
                                           MP_WRITABLE | MP_CONFIGURABLE);
                    }
                }
            }
            if (strcmp(ents[0].name, "Date") == 0) {
                /* Date.prototype carries the full surface (spec: every
                 * method non-enumerable, writable, configurable; own
                 * Symbol.toStringTag = "Date"; chain closes on the
                 * canonical Object.prototype). Instances are ordinary
                 * objects with the hidden \x01timeValue internal slot */
                uint32_t mn;
                const MNativeEntry* ments =
                    m_registry_table(MREG_DATE_METHODS, &mn);
                for (uint32_t k = 0; k < mn; k++) {
                    if (strcmp(ments[k].name, "@@toPrimitive") == 0)
                        continue; /* symbol-keyed plant below */
                    MFn* mfn = m_native_fn_at_impl(vm,
                                                   sSegOff[MREG_DATE_METHODS] + k);
                    mfn->name = ments[k].name;
                    MValue key =
                        m_ptr_value(m_string_new(ments[k].name,
                                                 (uint32_t)strlen(ments[k].name)));
                    m_object_set(methods, key, m_fn_value(mfn));
                    m_object_set_attrs(methods, key,
                                       MP_WRITABLE | MP_CONFIGURABLE);
                }
                methods->proto = m_object_proto_object();
            }
            if (strcmp(ents[0].name, "URL") == 0 ||
                strcmp(ents[0].name, "URLSearchParams") == 0) {
                MRegId mid = strcmp(ents[0].name, "URL") == 0
                                 ? MREG_URL_METHODS
                                 : MREG_URLSEARCHPARAMS_METHODS;
                uint32_t mn;
                const MNativeEntry* ments = m_registry_table(mid, &mn);
                for (uint32_t k = 0; k < mn; k++) {
                    MFn* mfn = m_native_fn_at_impl(vm, sSegOff[mid] + k);
                    mfn->name = ments[k].name;
                    m_object_set(methods,
                                 m_ptr_value(m_string_new(ments[k].name,
                                                          (uint32_t)strlen(ments[k].name))),
                                 m_fn_value(mfn));
                    /* spec 17: intrinsic prototype members are {w,e:false,c} */
                    m_object_set_attrs(methods,
                                 m_ptr_value(m_string_new(ments[k].name,
                                                          (uint32_t)strlen(ments[k].name))),
                                 MP_WRITABLE | MP_CONFIGURABLE);
                }
            }
            if (strcmp(ents[0].name, "EventSource") == 0) {
                /* the prototype gets the three public methods
                 * (the hidden \x01reconnect tick is never attached —
                 * it is resolved here and handed to the tier for the
                 * reconnect timer) plus node's connecting/open/closed
                 * constants on both the ctor and the prototype */
                uint32_t mn;
                const MNativeEntry* ments =
                    m_registry_table(MREG_EVENTSOURCE_METHODS, &mn);
                for (uint32_t k = 0; k < mn; k++) {
                    MString* nm = m_string_new(ments[k].name,
                                               (uint32_t)strlen(ments[k].name));
                    MFn* mfn = m_native_fn_at_impl(vm, sSegOff[MREG_EVENTSOURCE_METHODS] + k);
                    mfn->name = ments[k].name;
                    if (ments[k].name[0] == '\x01') {
                        m_eventsource_set_tick_value(m_fn_value(mfn));
                        continue;
                    }
                    m_object_set(methods, m_ptr_value(nm), m_fn_value(mfn));
                    /* spec 17: intrinsic prototype members are {w,e:false,c} */
                    m_object_set_attrs(methods, m_ptr_value(nm),
                                       MP_WRITABLE | MP_CONFIGURABLE);
                }
                static const char* kConstNames[] = { "CONNECTING", "OPEN", "CLOSED" };
                static const double kConstNums[] = { 0, 1, 2 };
                for (int k = 0; k < 3; k++) {
                    m_object_set(methods,
                                 m_ptr_value(m_string_new(kConstNames[k],
                                             (uint32_t)strlen(kConstNames[k]))),
                                 m_number_value(kConstNums[k]));
                    /* WHATWG const attribute: {w:false, e:false, c:false} */
                    m_object_set_attrs(methods,
                                 m_ptr_value(m_string_new(kConstNames[k],
                                             (uint32_t)strlen(kConstNames[k]))),
                                 0);
                }
            }
            if (strcmp(ents[0].name, "TextDecoder") == 0 ||
                strcmp(ents[0].name, "TextEncoder") == 0) {
                MRegId mid = ents[0].name[4] == 'D'
                                 ? MREG_TEXTDECODER_METHODS
                                 : MREG_TEXTENCODER_METHODS;
                uint32_t mn;
                const MNativeEntry* ments = m_registry_table(mid, &mn);
                for (uint32_t k = 0; k < mn; k++) {
                    MFn* mfn = m_native_fn_at_impl(vm, sSegOff[mid] + k);
                    mfn->name = ments[k].name;
                    m_object_set(methods,
                                 m_ptr_value(m_string_new(ments[k].name,
                                                          (uint32_t)strlen(ments[k].name))),
                                 m_fn_value(mfn));
                    /* spec 17: intrinsic prototype members are {w,e:false,c} */
                    m_object_set_attrs(methods,
                                 m_ptr_value(m_string_new(ments[k].name,
                                                          (uint32_t)strlen(ments[k].name))),
                                 MP_WRITABLE | MP_CONFIGURABLE);
                }
            }
            if (strcmp(ents[0].name, "RegExp") == 0) {
                uint32_t mn;
                const MNativeEntry* ments =
                    m_registry_table(MREG_REGEXP_METHODS, &mn);
                for (uint32_t k = 0; k < mn; k++) {
                    MFn* mfn = m_native_fn_at_impl(vm,
                                                   sSegOff[MREG_REGEXP_METHODS] + k);
                    mfn->name = ments[k].name;
                    MValue mk = m_ptr_value(m_string_new(ments[k].name,
                                                          (uint32_t)strlen(ments[k].name)));
                    m_object_set(methods, mk, m_fn_value(mfn));
                    m_object_set_attrs(methods, mk,
                                       MP_WRITABLE | MP_CONFIGURABLE);
                }
                /* the accessor faces — source/flags/the booleans
                 * + hasIndices are prototype accessors (node's law), each
                 * RequireInternalSlot'd to [[RegExpMatcher]]. Non-writable,
                 * non-enumerable, configurable */
                const MNativeEntry* g_ = m_registry_table(MREG_REGEXP_FACE_GETTERS, &mn);
                for (uint32_t k = 0; k < mn; k++) {
                    MFn* gfn = m_native_fn_at_impl(vm,
                                                   sSegOff[MREG_REGEXP_FACE_GETTERS] + k);
                    /* the spec's accessor get-functions are named
                     * "get flags" / "get global" … (node-probed) */
                    size_t gnl = strlen(g_[k].name) + 5;
                    char* gn = malloc(gnl);
                    if (!gn) m_fatal("out of memory");
                    snprintf(gn, gnl, "get %s", g_[k].name);
                    gfn->name = gn;
                    MValue gk = m_ptr_value(m_string_new(g_[k].name,
                                                         (uint32_t)strlen(g_[k].name)));
                    m_object_set_accessor_attrs(methods, gk,
                                                 m_fn_value(gfn),
                                                 M_UNDEFINED,
                                                 MP_CONFIGURABLE);
                }
                /* spec: %RegExp.prototype%[[Prototype]] is %Object.prototype%
                 * (node: isPrototypeOf(RegExp.prototype) === true; owns the
                 * kinds) */
                methods->proto = m_object_proto_object();
            }
            FnProp* p = m_fnprops_attach(vm, fn);
            p->proto = methods;
            /* spec prototype.constructor: instances inherit their
             * constructor through the chain (thrown errors satisfy
             * e.constructor === TypeError, harnesses depend on it) */
            m_object_set(methods,
                         m_ptr_value(m_string_new("constructor", 11)),
                         m_fn_value(fn));
            /* spec: intrinsic prototype constructor is w:true, e:false,
             * c:true (an overwrite re-uses the slot's attrs — Error/TypedArray
             * were planted earlier with {w,c}) */
            m_object_set_attrs(methods,
                         m_ptr_value(m_string_new("constructor", 11)),
                         MP_WRITABLE | MP_CONFIGURABLE);
            if (strcmp(ents[0].name, "RegExp") == 0) {
                /* node: constructor { writable, non-enum, configurable }
                 * on every prototype — the RegExp-face tier rule */
                m_object_set_attrs(methods,
                                   m_ptr_value(m_string_new("constructor", 11)),
                                   MP_WRITABLE | MP_CONFIGURABLE);
            }
            if (strcmp(ents[0].name, "Object") == 0) {
                /* — the object-chain foundation:
                 * Object.prototype becomes a real carrier — the same
                 * object every plain literal chains to — holding its
                 * claimed surface as non-enumerable own props with the
                 * same fn identities the receiver arms resolve (node's
                 * 12-name own list stays out-of-profile: the Annex-B quartet,
                 * isPrototypeOf and toLocaleString are out) */
                sObjectProtoObj = methods;
                static const char* const kSurf[] = {
                    "hasOwnProperty", "propertyIsEnumerable",
                    "isPrototypeOf",
                    "toString", "valueOf"
                };
                for (uint32_t k = 0;
                     k < sizeof kSurf / sizeof kSurf[0]; k++) {
                    /* the char-arm of the segment lookup (kSurf is
                     * ASCII; native_in_segment_str wants MString*) */
                    int n = native_in_segment(MREG_OBJECT, kSurf[k]);
                    if (n < 0) continue;
                    MValue key = m_ptr_value(m_string_ascii(kSurf[k]));
                    m_object_set(methods, key,
                                m_fn_value(m_native_fn_at_impl(vm, (uint32_t)n)));
                    m_object_set_attrs(methods, key,
                                      MP_WRITABLE | MP_CONFIGURABLE);
                }
                /* — the B.2.2.1 __proto__ accessor pair
                 * (node's own-key order: valueOf,__proto__,toLocaleString):
                 * configurable, non-enumerable; the getter is
                 * GetPrototypeOf over ToObject, the setter is
                 * OrdinarySetPrototypeOf over RequireObjectCoercible */
                {
                    MFn* gfn = m_native_fn_at_impl(vm,
                        sSegOff[MREG_OBJECT_DUNDER] + 0);
                    gfn->name = "get __proto__";
                    MFn* sfn = m_native_fn_at_impl(vm,
                        sSegOff[MREG_OBJECT_DUNDER] + 1);
                    sfn->name = "set __proto__";
                    m_object_set_accessor_attrs(methods,
                        m_ptr_value(m_string_ascii("__proto__")),
                        m_fn_value(gfn), m_fn_value(sfn),
                        MP_CONFIGURABLE);
                }
                {
                    int n = native_in_segment(MREG_OBJECT, "toLocaleString");
                    if (n >= 0) {
                        MValue key = m_ptr_value(m_string_ascii("toLocaleString"));
                        m_object_set(methods, key,
                                    m_fn_value(m_native_fn_at_impl(vm, (uint32_t)n)));
                        m_object_set_attrs(methods, key,
                                          MP_WRITABLE | MP_CONFIGURABLE);
                    }
                }
                /* constructor is non-enumerable on every prototype in
                 * node — now that chains flow, enumerable props would
                 * leak into every for-in */
                m_object_set_attrs(methods,
                                   m_ptr_value(m_string_new("constructor", 11)),
                                   MP_WRITABLE | MP_CONFIGURABLE);
            }
            if (g[i].staticCount > 0 || g[i].constCount > 0) {
                MObject* statics = m_object_new();
                uint32_t sn = 0;
                /* the typed-array tier: the typed-array kind
                 * ctors inherit the %TypedArray% statics (of/from) through
                 * the fnProto link instead of owning them — node's
                 * getOwnPropertyNames(Uint8Array) has no from/of */
                int taStatics = g[i].staticRegs == MREG_TYPEDARRAY_STATICS;
                const MNativeEntry* ents2 = g[i].staticCount > 0 && !taStatics
                    ? m_registry_table(g[i].staticRegs, &sn) : NULL;
                /* the registry table owns the count */
                for (uint32_t k = 0; k < (ents2 ? sn : 0); k++) {
                    MString* nm = m_string_new(ents2[k].name,
                                               (uint32_t)strlen(ents2[k].name));
                    /* spec: %Number%.parseInt/parseFloat are the global
                     * parseInt/parseFloat — the same intrinsics, not
                     * shadow twins (ES2015 19.1.3.7/8) */
                    MFn* sfn = NULL;
                    if (strcmp(g[i].name, "Number") == 0) {
                        if (strcmp(ents2[k].name, "parseInt") == 0)
                            sfn = m_native_fn_at_impl(
                                vm, sSegOff[MREG_PARSE_INT]);
                        else if (strcmp(ents2[k].name, "parseFloat") == 0)
                            sfn = m_native_fn_at_impl(
                                vm, sSegOff[MREG_PARSE_FLOAT]);
                    }
                    if (!sfn)
                        sfn = m_native_fn_at_impl(vm, sSegOff[g[i].staticRegs] + k);
                    sfn->name = ents2[k].name;
                    m_object_set(statics, m_ptr_value(nm), m_fn_value(sfn));
                    /* spec: intrinsic statics are non-enumerable
                     * (w/c stay writable/configurable in mikro's slice) */
                    m_object_set_attrs(statics, m_ptr_value(nm),
                                       MP_WRITABLE | MP_CONFIGURABLE);
                }
                /* numeric ctor constants (Number.POSITIVE_INFINITY, …) ride
                 * the same statics side-object — fnstatic lookup is a
                 * plain m_object_get, any value type works. Spec: these
                 * are not writable/configurable/enumerable (ES2017
                 * 19.2.4/6.1.6.2): the own-attr checks enforce the
                 * strict TypeError on write and delete */
                for (uint32_t k = 0; k < g[i].constCount; k++) {
                    MString* nm = m_string_new(g[i].consts[k].name,
                                               (uint32_t)strlen(g[i].consts[k].name));
                    m_object_set(statics, m_ptr_value(nm),
                                 m_number_value(g[i].consts[k].num));
                    m_object_set_attrs(statics, m_ptr_value(nm), 0);
                }
                p->props = statics;
            }
            /* spec: NativeError ctors chain to %Error% (node's
             * getPrototypeOf(TypeError) === Error); AggregateError
             * likewise. mikro ships no %Function.prototype% — that
             * absence stays documented, so the explicit fnProto link
             * carries the spec chain for the error family only */
            if (strcmp(ents[0].name, "AggregateError") == 0
                || strcmp(ents[0].name, "TypeError") == 0
                || strcmp(ents[0].name, "RangeError") == 0
                || strcmp(ents[0].name, "SyntaxError") == 0
                || strcmp(ents[0].name, "ReferenceError") == 0
                || strcmp(ents[0].name, "EvalError") == 0
                || strcmp(ents[0].name, "URIError") == 0) {
                int ei = host_global_index("Error");
                if (ei >= 0 && m_is_fn(vm->globals[ei]))
                    p->fnProto = vm->globals[ei];
            }
            /* spec: every constructor exposes `.prototype` — after the
             * statics attach, which replaces p->props wholesale. Node's
             * attrs: {writable: false, enumerable: false,
             * configurable: false} (spec 10.2.4) — read-only and
             * non-configurable, the strict-write TypeError law.
             * the call-only es intrinsics (parseInt, isNaN,
             * the URI pair, encodeURIComponent…) are plain functions —
             * node carries no own .prototype on them (probed); Symbol
             * keeps its own .prototype (node: configurable:false) */
            int esCallOnly = native_is_call_only(ents[0].name) &&
                             strcmp(ents[0].name, "Symbol") != 0;
            if (!p->props) p->props = m_object_new();
            if (!esCallOnly) {
                m_object_set(p->props,
                             m_ptr_value(m_string_new("prototype", 9)),
                             m_obj_value(p->proto));
                m_object_set_attrs(p->props,
                                   m_ptr_value(m_string_new("prototype", 9)), 0);
            }
            if (strcmp(ents[0].name, "Symbol") == 0) {
                /* well-knowns: each a fresh identity (Symbol.iterator !==
                 * Symbol.match always), desc "Symbol.<name>" per spec,
                 * installed as data props next to for/keyFor */
                uint32_t wn;
                const char* const* wk = m_symbol_wellknowns(&wn);
                for (uint32_t k = 0; k < wn; k++) {
                    size_t dn = 7 + strlen(wk[k]);
                    char* desc = malloc(dn + 1);
                    if (!desc) m_fatal("out of memory");
                    snprintf(desc, dn + 1, "Symbol.%s", wk[k]);
                    MString* nm = m_string_new(wk[k], (uint32_t)strlen(wk[k]));
                    m_object_set(p->props, m_ptr_value(nm),
                                 m_sym_value(m_symbol_new(desc)));
                    /* spec: well-known symbols are nc, nc, nc */
                    m_object_set_attrs(p->props, m_ptr_value(nm), 0);
                    free(desc);
                }
                /* Symbol.prototype [ @@toPrimitive ] — thisSymbolValue, the
                 * spec fn (GetMethod target for boxed symbols): the
                 * identity just minted above rides the props registry
                 * under the "toPrimitive" string key */
                MValue dateSym = M_UNDEFINED;
                {
                    MValue* skv = m_object_find(p->props,
                                        m_ptr_value(m_string_ascii("toPrimitive")));
                    int tp = native_in_segment(MREG_SYMBOL_METHODS,
                                                "@@toPrimitive");
                    if (skv && m_is_sym(*skv) && tp >= 0) {
                        dateSym = *skv;
                        m_object_set(methods, dateSym,
                                     m_fn_value(m_native_fn_at_impl(vm,
                                         (uint32_t)tp)));
                        m_object_set_attrs(methods, dateSym,
                                           MP_CONFIGURABLE);
                    }
                }
                /* Date.prototype [ @@toPrimitive ] — the OrdinaryToPrimitive
                 * face (spec 20.3.4.45), symbol-keyed mint (she is minted
                 * after the Date block ran, so the plant lives here with
                 * the other well-knowns) — node's attrs {w:true, e:false,
                 * c:true} */
                if (m_is_sym(dateSym)) {
                    int di = host_global_index("Date");
                    MValue dgv = di >= 0 ? vm->globals[di] : M_UNDEFINED;
                    int tp = native_in_segment(MREG_DATE_METHODS,
                                               "@@toPrimitive");
                    FnProp* dp = m_is_fn(dgv) ? fnprops_find(m_as_fn(dgv)) : NULL;
                    if (dp && dp->proto && tp >= 0) {
                        MFn* sfn = m_native_fn_at_impl(vm, (uint32_t)tp);
                        m_native_fn_set_name(sfn, "[Symbol.toPrimitive]");
                        m_object_set(dp->proto, dateSym, m_fn_value(sfn));
                        m_object_set_attrs(dp->proto, dateSym,
                                           MP_CONFIGURABLE);
                    }
                }
                /* %Symbol.prototype% carries its own @@toStringTag
                 * ("Symbol"), node's attrs {w:false e:false c:true} — the
                 * Symbol global is not in the snapshot table, so the
                 * plant lives here (well-known symbols are planted under
                 * string keys; .find rides the content compare) */
                {
                    MValue* tag = m_object_find(p->props,
                                                m_ptr_value(m_string_ascii("toStringTag")));
                    if (tag && m_is_sym(*tag)) {
                        m_object_set(methods, *tag,
                                     m_ptr_value(m_string_ascii("Symbol")));
                        m_object_set_attrs(methods, *tag, MP_CONFIGURABLE);
                    }
                }
                /* spec: %Symbol.prototype%[[Prototype]] is
                 * %Object.prototype% (node: getPrototypeOf(
                 * Symbol.prototype) === Object.prototype) — the one kind
                 * the snapshot table does not re-chain, so the canon
                 * close lives here; without it the kind inherited no
                 * Object.prototype surface at all (hasOwnProperty read
                 * undefined) */
                methods->proto = m_object_proto_object();
            }
            vm->globals[i] = m_fn_value(fn);
            continue;
        }
        MObject* obj = m_object_new();
        /* namespace constants (Math.PI etc.): spec attributes are
         * writable:false, enumerable:false, configurable:false */
        for (uint32_t k = 0; k < g[i].constCount; k++) {
            MString* name = m_string_new(g[i].consts[k].name,
                                          (uint32_t)strlen(g[i].consts[k].name));
            m_object_set(obj, m_ptr_value(name),
                         m_number_value(g[i].consts[k].num));
            m_object_set_attrs(obj, m_ptr_value(name), 0);
        }
        uint32_t n;
        const MNativeEntry* ents = m_registry_table(g[i].natives, &n);
        for (uint32_t k = 0; k < n; k++) {
            MString* name = m_string_new(ents[k].name,
                                          (uint32_t)strlen(ents[k].name));
            MFn* fn = m_native_fn_at_impl(vm, sSegOff[g[i].natives] + k);
            fn->name = ents[k].name; /* shared static strings: fine — static */
            m_object_set(obj, m_ptr_value(name), m_fn_value(fn));
            m_object_set_attrs(obj, m_ptr_value(name),
                               MP_WRITABLE | MP_CONFIGURABLE);
        }
        vm->globals[i] = m_obj_value(obj);
    }
    /* %RegExp.prototype%[@@match/@@search/@@replace/@@split] —
     * the spec methods (21.2.5.2/.5.8/.5.10/.5.12), symbol-keyed on the
     * shared RegExp methods proto. Planted after the registry loop: the
     * well-known symbol identities exist only once the Symbol ctor's
     * second pass has minted them. */
    {
        int gi = host_global_index("RegExp");
        MValue rv = gi >= 0 ? vm->globals[gi] : M_UNDEFINED;
        if (m_is_fn(rv)) {
            FnProp* fp = fnprops_find(m_as_fn(rv));
            if (fp && fp->proto) {
                uint32_t rsn;
                const MNativeEntry* rsents =
                    m_registry_table(MREG_REGEXP_SYMBOL_METHODS, &rsn);
                for (uint32_t k = 0; k < rsn; k++) {
                    MValue sym = sym_boot_symbol(vm, rsents[k].name + 2);
                    if (!m_is_sym(sym)) continue;
                    MFn* sfn = m_native_fn_at_impl(
                        vm, sSegOff[MREG_REGEXP_SYMBOL_METHODS] + k);
                    {
                        const char* nm = rsents[k].name;
                        const char* nb =
                            !strcmp(nm, "@@match") ? "[Symbol.match]" :
                            !strcmp(nm, "@@search") ? "[Symbol.search]" :
                            !strcmp(nm, "@@replace") ? "[Symbol.replace]" :
                            !strcmp(nm, "@@split") ? "[Symbol.split]"
                                                     : "[Symbol.matchAll]";
                        m_native_fn_set_name(sfn, nb);
                    }
                    m_object_set(fp->proto, sym, m_fn_value(sfn));
                    m_object_set_attrs(fp->proto, sym,
                                       MP_WRITABLE | MP_CONFIGURABLE);
                }
            }
        }
    }
    /* namespace protos: Math and JSON chain to the canonical
     * Object.prototype (node: getPrototypeOf(Math) === Object.prototype);
     * globalThis/console/process keep their own flat shapes */
    for (uint32_t i = 0; i < nGlobals; i++) {
        if (g[i].isCtor) continue;
        if (!m_is_obj(vm->globals[i])) continue;
        if (strcmp(g[i].name, "Math") == 0 ||
            strcmp(g[i].name, "JSON") == 0) {
            MObject* o = m_as_obj(vm->globals[i]);
            if (!o->proto) o->proto = m_object_proto_object();
        }
    }
    /* globalThis: the flat-model global object — a snapshot carrying
     * every global (ctor functions and namespaces alike) as data props,
     * plus the spec self-reference. Written after the loop so every
     * slot is populated (names are stable; values are whatever each
     * row materialized). Dynamic name→value resolution still goes
     * through the compile-time global table — this is the dynamic
     * access surface only. */
    {
        int gtIdx = host_global_index("globalThis");
        if (gtIdx >= 0 && m_is_obj(vm->globals[gtIdx])) {
            MObject* gt = m_as_obj(vm->globals[gtIdx]);
            for (uint32_t i = 0; i < nGlobals; i++) {
                MString* nm = m_string_new(g[i].name,
                                           (uint32_t)strlen(g[i].name));
                m_object_set(gt, m_ptr_value(nm), vm->globals[i]);
                /* spec (the global object): NaN/Infinity are
                 * {w:false, e:false, c:false}; every other global
                 * binding is {w:true, e:false, c:true} */
                int isConst = strcmp(g[i].name, "NaN") == 0 ||
                              strcmp(g[i].name, "Infinity") == 0;
                m_object_set_attrs(gt, m_ptr_value(nm),
                    isConst ? 0 : (MP_WRITABLE | MP_CONFIGURABLE));
            }
            /* spec: the global object owns an "undefined" binding
             * ({v: undefined, w:false, e:false, c:false}) */
            {
                MValue uk = m_ptr_value(m_string_ascii("undefined"));
                m_object_set(gt, uk, M_UNDEFINED);
                m_object_set_attrs(gt, uk, 0);
            }
            /* spec: globalThis.globalThis === globalThis (the loop above
             * already set it to itself once its own row processed) */
        }
    }
    /* the namespace/kind-prototype @@toStringTag plants, after
     * every global is built — the tag keys must be the well-known symbol
     * identity the Symbol global minted (m_object_tag_of matches by
     * desc, but spec reads need the real identity too). node's own
     * list, probed on node 26: Math, JSON carry own tags; Map/Set/
     * WeakMap/WeakSet/Promise/ArrayBuffer/DataView/Symbol prototypes
     * carry theirs; nothing else does. attrs {w:false e:false c:true}. */
    {
        int symGi = host_global_index("Symbol");
        MValue tagSym = M_UNDEFINED;
        if (symGi >= 0 && m_is_fn(vm->globals[symGi])) {
            FnProp* sp = fnprops_find(m_as_fn(vm->globals[symGi]));
            MValue* tag = sp && sp->props
                ? m_object_find(sp->props, m_ptr_value(m_string_ascii("toStringTag")))
                : NULL;
            if (tag) tagSym = *tag;
        }
        if (m_is_sym(tagSym)) {
            static const struct { const char* g; const char* tag; } kTags[] = {
                {"Math", "Math"}, {"JSON", "JSON"},
            };
            for (uint32_t t = 0; t < sizeof kTags / sizeof kTags[0]; t++) {
                int gi = host_global_index(kTags[t].g);
                if (gi < 0) continue;
                MValue target = vm->globals[gi];
                if (!m_is_obj(target)) continue;
                MString* tagStr = m_string_new(kTags[t].tag, (uint32_t)strlen(kTags[t].tag));
                m_object_set(m_as_obj(target), tagSym, m_ptr_value(tagStr));
                m_object_set_attrs(m_as_obj(target), tagSym, MP_CONFIGURABLE);
            }
        }
        /* the iterator prototype singletons (node's own list): each is a
         * plain object chained to the shared %IteratorPrototype% base
         * (itself tagged "Iterator" — node's ancestry), with an own
         * @@toStringTag ({w:false e:false c:true}) — mint attaches by
         * the next-native offset. Object.prototype.toString's tag
         * consult then names them for free */
        /* — the %IteratorPrototype% singleton (ES2025 host surface) —
         * created once (memoized helper); the family protos chain to
         * it below, and the Iterator ctor's .prototype is this same
         * object. Tag best-effort. */
        MObject* base = iter_base_proto_create(vm);
        static const char* kIterTags[] = {
            "Array Iterator", "Set Iterator", "Map Iterator", "String Iterator",
        };
        for (int k = 0; k < 4; k++) {
            MObject* o = m_object_new();
            o->proto = sIteratorBaseProto;
            if (m_is_sym(tagSym)) {
                MString* tagStr = m_string_new(kIterTags[k],
                                               (uint32_t)strlen(kIterTags[k]));
                m_object_set(o, tagSym, m_ptr_value(tagStr));
                m_object_set_attrs(o, tagSym, MP_CONFIGURABLE);
            }
            sIterProtos[k] = o;
        }
        /* — %RegExpStringIteratorPrototype% — node chains it to
         * %IteratorPrototype% with an own "next" and an own @@toStringTag
         * ({c} only; @@iterator self resolves through the base). */
        {
            MObject* o = m_object_new();
            o->proto = sIteratorBaseProto;
            if (m_is_sym(tagSym)) {
                MString* tagStr = m_string_new("RegExp String Iterator",
                                               (uint32_t)strlen("RegExp String Iterator"));
                m_object_set(o, tagSym, m_ptr_value(tagStr));
                m_object_set_attrs(o, tagSym, MP_CONFIGURABLE);
            }
            MFn* nf = m_native_fn_at(vm,
                sSegOff[MREG_ITER_BUILTINS] + 17);
            m_native_fn_set_name(nf, "next");
            m_object_set(o, m_ptr_value(m_string_ascii("next")),
                         m_fn_value(nf));
            m_object_set_attrs(o, m_ptr_value(m_string_ascii("next")),
                               MP_WRITABLE | MP_CONFIGURABLE);
            sRegExpIterProto = o;
        }
        /* node-true: each family prototype owns its "next" and an
         * @@iterator self-return (never an own property of the minted
         * instances — so a monkey-patched prototype "next" is honored
         * by every iterator in the family). Non-enumerable {w,c}.
         * Slots 1/3/5/7 are the unified family next natives; slot 11
         * is the @@iterator self native */
        {
            static const struct { uint32_t proto; uint32_t nextOff; }
            kNextPlants[] = {
                {0, 1}, {1, 3}, {2, 5}, {3, 7},
            };
            for (int k = 0; k < 4; k++) {
                MObject* o = sIterProtos[kNextPlants[k].proto];
                MFn* nf = m_native_fn_at(vm,
                    sSegOff[MREG_ITER_BUILTINS] + kNextPlants[k].nextOff);
                m_native_fn_set_name(nf, "next");
                m_object_set(o, m_ptr_value(m_string_ascii("next")),
                             m_fn_value(nf));
                m_object_set_attrs(o,
                    m_ptr_value(m_string_ascii("next")),
                    MP_WRITABLE | MP_CONFIGURABLE);
                MFn* sf = m_native_fn_at(vm,
                    sSegOff[MREG_ITER_BUILTINS] + 11);
                int gi = host_global_index("Symbol");
                MValue sv2 = gi >= 0 ? vm->globals[gi] : M_UNDEFINED;
                MValue iterSym2 = M_UNDEFINED;
                if (m_is_fn(sv2)) {
                    FnProp* fp2 = fnprops_find(m_as_fn(sv2));
                    if (fp2 && fp2->props)
                        iterSym2 = m_object_get(fp2->props,
                                    m_ptr_value(m_string_ascii("iterator")));
                }
                if (m_is_sym(iterSym2)) {
                    m_object_set(o, iterSym2, m_fn_value(sf));
                    m_object_set_attrs(o, iterSym2,
                                       MP_WRITABLE | MP_CONFIGURABLE);
                }
            }
        }
        /* — the ES2025 host surface on %IteratorPrototype% —
         * node's own keys in node's order: constructor, reduce,
         * toArray, forEach, some, every, find, map, filter, take,
         * drop, flatMap. constructor + the two symbol-keyed members
         * (@@iterator self, @@dispose) carry node's own attrs. */
        {
            /* spec sec-iteratorprototype.constructor: an accessor pair
             * {get: returns %Iterator%, set: SetterThatIgnoresPrototype-
             * Properties over %Iterator.prototype% as home}, {c} only */
            MValue cKey = m_ptr_value(m_string_ascii("constructor"));
            MFn* gctor = m_native_fn_at_impl(vm, sSegOff[MREG_ITERATOR] + 1);
            MFn* sctor = m_native_fn_at_impl(vm, sSegOff[MREG_ITERATOR] + 2);
            m_object_set_accessor_attrs(base, cKey,
                                        m_fn_value(gctor), m_fn_value(sctor),
                                        MP_CONFIGURABLE); /* {c} only */
            static const char* const kIterMethOrder[] = {
                "reduce", "toArray", "forEach", "some", "every", "find",
                "map", "filter", "take", "drop", "flatMap",
            };
            for (uint32_t k = 0;
                 k < sizeof kIterMethOrder / sizeof kIterMethOrder[0];
                 k++) {
                int seg = native_in_segment(MREG_ITERATOR_METHODS,
                                            kIterMethOrder[k]);
                if (seg < 0)
                    m_fatal("internal: iterator method %s missing",
                            kIterMethOrder[k]);
                MFn* mfn = m_native_fn_at_impl(vm, (uint32_t)seg);
                mfn->name = kIterMethOrder[k];
                MValue mkey = m_ptr_value(m_string_ascii(kIterMethOrder[k]));
                m_object_set(base, mkey, m_fn_value(mfn));
                m_object_set_attrs(base, mkey,
                                   MP_WRITABLE | MP_CONFIGURABLE);
            }
            int iseg = native_in_segment(MREG_ITER_BUILTINS, "[Symbol.iterator]");
            MValue iterSym3 = sym_boot_symbol(vm, "iterator");
            if (iseg >= 0 && m_is_sym(iterSym3)) {
                MFn* sf = m_native_fn_at_impl(vm, (uint32_t)iseg);
                m_object_set(base, iterSym3, m_fn_value(sf));
                m_object_set_attrs(base, iterSym3,
                                   MP_WRITABLE | MP_CONFIGURABLE);
            }
            /* @@toStringTag "Iterator" — planted after @@iterator,
             * node's symbol order; the spec accessor pair {get: returns
             * "Iterator", set: SetterThatIgnoresPrototypeProperties},
             * {c} only */
            if (m_is_sym(tagSym)) {
                MFn* gtag = m_native_fn_at_impl(vm, sSegOff[MREG_ITERATOR] + 3);
                MFn* stag = m_native_fn_at_impl(vm, sSegOff[MREG_ITERATOR] + 4);
                m_object_set_accessor_attrs(base, tagSym,
                                            m_fn_value(gtag), m_fn_value(stag),
                                            MP_CONFIGURABLE); /* {c} only */
            }
            int dseg = native_in_segment(MREG_ITERATOR_METHODS, "@@dispose");
            MValue dispSym = sym_boot_symbol(vm, "dispose");
            if (dseg >= 0 && m_is_sym(dispSym)) {
                MFn* df = m_native_fn_at_impl(vm, (uint32_t)dseg);
                m_native_fn_set_name(df, "[Symbol.dispose]");
                m_object_set(base, dispSym, m_fn_value(df));
                m_object_set_attrs(base, dispSym,
                                   MP_WRITABLE | MP_CONFIGURABLE);
            }
        }
        /* — %IteratorHelperPrototype% (shared by map/filter/take/drop/
         * flatMap instances) and %WrapForValidIteratorPrototype% —
         * plain objects chained to %IteratorPrototype%; own keys:
         * next, return (+ @@toStringTag "Iterator Helper" on the
         * helper one, node's attrs {c}). node: the wrap prototype is
         * not tagged (the tag resolves from the base). */
        {
            MObject* hp = m_object_new();
            hp->proto = base;
            if (m_is_sym(tagSym)) {
                MString* t = m_string_new("Iterator Helper", 15);
                m_object_set(hp, tagSym, m_ptr_value(t));
                m_object_set_attrs(hp, tagSym, MP_CONFIGURABLE);
            }
            MFn* hnext = m_native_fn_at(vm,
                sSegOff[MREG_ITER_HELPER_METHODS] + 0);
            m_native_fn_set_name(hnext, "next");
            MValue hnKey = m_ptr_value(m_string_ascii("next"));
            m_object_set(hp, hnKey, m_fn_value(hnext));
            m_object_set_attrs(hp, hnKey, MP_WRITABLE | MP_CONFIGURABLE);
            MFn* hret = m_native_fn_at(vm,
                sSegOff[MREG_ITER_HELPER_METHODS] + 1);
            m_native_fn_set_name(hret, "return");
            MValue hrKey = m_ptr_value(m_string_ascii("return"));
            m_object_set(hp, hrKey, m_fn_value(hret));
            m_object_set_attrs(hp, hrKey, MP_WRITABLE | MP_CONFIGURABLE);
            sIteratorHelperProto = hp;

            MObject* wp = m_object_new();
            wp->proto = base;
            MFn* wnext = m_native_fn_at(vm,
                sSegOff[MREG_WRAP_ITER_METHODS] + 0);
            m_native_fn_set_name(wnext, "next");
            MValue wnKey = m_ptr_value(m_string_ascii("next"));
            m_object_set(wp, wnKey, m_fn_value(wnext));
            m_object_set_attrs(wp, wnKey, MP_WRITABLE | MP_CONFIGURABLE);
            MFn* wret = m_native_fn_at(vm,
                sSegOff[MREG_WRAP_ITER_METHODS] + 1);
            m_native_fn_set_name(wret, "return");
            MValue wrKey = m_ptr_value(m_string_ascii("return"));
            m_object_set(wp, wrKey, m_fn_value(wret));
            m_object_set_attrs(wp, wrKey, MP_WRITABLE | MP_CONFIGURABLE);
            sWrapForValidIterProto = wp;
        }
    }
    /* — %TypedArray%: the abstract intrinsic —
     * node's getPrototypeOf(Uint8Array) is the shared %TypedArray%
     * function, whose .prototype is the single shared methods object
     * every kind prototype chains to. Planted once, before the kind
     * rows below run, so their protos can chain to it. not a global —
     * node: typeof TypedArray === 'undefined'. */
    {
        MFn* taFn = m_native_fn_at_impl(vm, sSegOff[MREG_TA_INTRINSIC]);
        MObject* proto = m_object_new();
        sTaIntrinsic = taFn;
        sTaSharedProto = proto;
        proto->proto = m_object_proto_object();
        /* constructor — first own key (overwrite re-uses the slot) */
        m_object_set(proto, m_ptr_value(m_string_ascii("constructor")),
                     m_fn_value(taFn));
        m_object_set_attrs(proto,
                           m_ptr_value(m_string_ascii("constructor")),
                           MP_WRITABLE | MP_CONFIGURABLE); /*   */
        /* the four figure accessors — node's own-key order:
         * constructor, buffer, byteLength, byteOffset, length */
        static const char* kGetterNames[4] = {
            "buffer", "byteLength", "byteOffset", "length",
        };
        for (int g = 0; g < 4; g++) {
            MFn* gfn = m_native_fn_at_impl(vm, sSegOff[MREG_TA_GETTERS] +
                                               (uint32_t)g);
            m_object_set_accessor_attrs(proto,
                                        m_ptr_value(m_string_ascii(kGetterNames[g])),
                                        m_fn_value(gfn), M_UNDEFINED,
                                        MP_CONFIGURABLE);
        }
        /* the shared method segment, planted in node's own-key order —
         * entries, keys, values first, then the rest of node's sequence
         * (node 26: … subarray, toReversed, toSorted, with, toLocaleString,
         * toString) */
        static const char* kSharedOrder[] = {
            "entries", "keys", "values",
            "at", "copyWithin", "every", "fill", "filter", "find",
            "findIndex", "findLast", "findLastIndex", "forEach",
            "includes", "indexOf", "join", "lastIndexOf", "map",
            "reverse", "reduce", "reduceRight", "set", "slice", "some",
            "sort", "subarray", "toReversed", "toSorted", "with",
            "toLocaleString", "toString",
        };
        for (uint32_t k = 0;
             k < sizeof kSharedOrder / sizeof kSharedOrder[0]; k++) {
            MValue mkey = m_ptr_value(m_string_ascii(kSharedOrder[k]));
            /* spec/node: %TypedArray%.prototype.toString is
             * %Array.prototype%.toString — the same intrinsic */
            if (strcmp(kSharedOrder[k], "toString") == 0) {
                int aseg = native_in_segment(MREG_ARRAY, "toString");
                if (aseg >= 0) {
                    m_object_set(proto, mkey,
                                 m_fn_value(m_native_fn_at_impl(
                                     vm, (uint32_t)aseg)));
                    m_object_set_attrs(proto, mkey,
                                       MP_WRITABLE | MP_CONFIGURABLE);
                    continue;
                }
            }
            int seg = native_in_segment(MREG_TYPEDARRAY_SHARED,
                                           kSharedOrder[k]);
            if (seg < 0) continue;
            MFn* mfn = m_native_fn_at_impl(vm, (uint32_t)seg);
            m_object_set(proto, mkey, m_fn_value(mfn));
            m_object_set_attrs(proto, mkey,
                               MP_WRITABLE | MP_CONFIGURABLE); /*   */
        }
        /* Symbol.iterator === values (fn name 'values'), node:
         * writable true, enumerable false, configurable true */
        int si = host_global_index("Symbol");
        MValue sv = si >= 0 ? vm->globals[si] : M_UNDEFINED;
        MValue iterSym = M_UNDEFINED, tagSym = M_UNDEFINED;
        if (m_is_fn(sv)) {
            FnProp* sp = fnprops_find(m_as_fn(sv));
            if (sp && sp->props) {
                MValue* iter = m_object_find(sp->props,
                    m_ptr_value(m_string_ascii("iterator")));
                MValue* tag = m_object_find(sp->props,
                    m_ptr_value(m_string_ascii("toStringTag")));
                if (iter && m_is_sym(*iter)) iterSym = *iter;
                if (tag && m_is_sym(*tag)) tagSym = *tag;
            }
        }
        int vseg = native_in_segment(MREG_TYPEDARRAY_SHARED, "values");
        if (m_is_sym(iterSym) && vseg >= 0) {
            m_object_set(proto, iterSym,
                         m_fn_value(m_native_fn_at_impl(vm,
                                                        (uint32_t)vseg)));
            m_object_set_attrs(proto, iterSym,
                               MP_WRITABLE | MP_CONFIGURABLE); /*   */
        }
        /* Symbol.toStringTag — v8's brand-check accessor: instances of
         * any specific kind read their own tag; everything else reads
         * undefined (never a throw) */
        if (m_is_sym(tagSym)) {
            MFn* tgfn = m_native_fn_at_impl(vm, sSegOff[MREG_TA_GETTERS] + 4);
            m_object_set_accessor_attrs(proto, tagSym, m_fn_value(tgfn),
                                        M_UNDEFINED, MP_CONFIGURABLE);
        }
        /* the intrinsic object itself: p->proto = the shared prototype
         * (mikro's ctor law), p->fnProto = M_NULL (mikro ships no
         * Function.prototype — node would link it there) */
        FnProp* p = m_fnprops_attach(vm, taFn);
        p->proto = proto;
        p->fnProto = M_NULL;
        p->props = m_object_new();
        static const char* kStaticNames[2] = {"from", "of"};
        for (int k = 0; k < 2; k++) {
            MFn* sfn = m_native_fn_at_impl(vm,
                sSegOff[MREG_TYPEDARRAY_STATICS] + (uint32_t)k);
            MValue skey = m_ptr_value(m_string_ascii(kStaticNames[k]));
            m_object_set(p->props, skey, m_fn_value(sfn));
            m_object_set_attrs(p->props, skey,
                               MP_WRITABLE | MP_CONFIGURABLE); /* node: nc */
        }
        /* the .prototype export: non-writable, non-enumerable,
         * non-configurable (node) */
        m_object_set(p->props,
                     m_ptr_value(m_string_ascii("prototype")),
                     m_obj_value(proto));
        m_object_set_attrs(p->props,
                           m_ptr_value(m_string_ascii("prototype")), 0);
    }

    /* Array/String/Number/Boolean/Map/Set/Promise prototype snapshots:
     * globals are function values (isCtor), so the planting writes their
     * FnProp — p->proto carries the snapshot, p->props["prototype"]
     * exposes it — with the same MFn identities the receiver arm
     * resolves by name, so `"ab".startsWith ===
     * String.prototype.startsWith` holds; `array.toString ===
     * Array.prototype.toString` keeps holding, and feature-detects
     * (typeof String.prototype.padStart) see the real surface */
    {
        static const struct { const char* globalName; MRegId seg; } kProtos[] = {
            {"Array", MREG_ARRAY},
            {"String", MREG_STRING},
            {"Number", MREG_NUMBER_METHODS},
            {"Boolean", MREG_BOOLEAN_METHODS},
            {"Map", MREG_MAP_METHODS},
            {"Set", MREG_SET_METHODS},
            {"WeakMap", MREG_WEAKMAP_METHODS},
            {"WeakSet", MREG_WEAKSET_METHODS},
            {"Promise", MREG_PROMISE_METHODS},
            {"WeakRef", MREG_WREF_METHODS},          /*  deref */
            {"FinalizationRegistry", MREG_FREG_METHODS}, /* register/unregister */
            /* the typed-array tier: kind protos plant only
             * the constructor identity + BYTES_PER_ELEMENT; the shared
             * method segment, the four figure accessors, @@iterator
             * and the @@toStringTag brand check live once on the
             * intrinsic's shared prototype (node: %TypedArray%.prototype);
             * ArrayBuffer/DataView keep their own surfaces */
            {"ArrayBuffer", MREG_ARRAYBUFFER_METHODS},
            {"DataView", MREG_DATAVIEW_METHODS},
            {"Int8Array", MREG_TYPEDARRAY_SHARED},
            {"Uint8Array", MREG_TYPEDARRAY_SHARED},
            {"Uint8ClampedArray", MREG_TYPEDARRAY_SHARED},
            {"Int16Array", MREG_TYPEDARRAY_SHARED},
            {"Uint16Array", MREG_TYPEDARRAY_SHARED},
            {"Int32Array", MREG_TYPEDARRAY_SHARED},
            {"Uint32Array", MREG_TYPEDARRAY_SHARED},
            {"Float32Array", MREG_TYPEDARRAY_SHARED},
            {"Float64Array", MREG_TYPEDARRAY_SHARED},
        };
        for (uint32_t pi = 0; pi < sizeof kProtos / sizeof kProtos[0]; pi++) {
            int gi = host_global_index(kProtos[pi].globalName);
            if (gi < 0 || !m_is_fn(vm->globals[gi])) continue;
            MFn* nsFn = m_as_fn(vm->globals[gi]);
            FnProp* p = m_fnprops_attach(vm, nsFn);
            MObject* proto = m_object_new();
            int taKind = m_typedarray_kind_of(vm, vm->globals[gi]);
            if (taKind >= 0) {
                /* the typed-array tier: kind protos plant only
                 * the constructor identity and BYTES_PER_ELEMENT — the
                 * method segment, the four figure accessors,
                 * Symbol.iterator and @@toStringTag live once on the
                 * intrinsic's shared prototype (planted above); the
                 * kinds inherit through the chain */
                m_object_set(proto,
                             m_ptr_value(m_string_ascii("constructor")),
                             m_fn_value(nsFn));
                m_object_set_attrs(proto,
                                   m_ptr_value(m_string_ascii("constructor")),
                                   MP_WRITABLE | MP_CONFIGURABLE);
                m_object_set(proto,
                             m_ptr_value(m_string_ascii("BYTES_PER_ELEMENT")),
                             m_number_value(
                                 (double)m_ta_kind_size((uint8_t)taKind)));
                /* node/spec: non-writable, non-enumerable, non-
                 * configurable (the for-in surface must not see it) */
                m_object_set_attrs(proto,
                                   m_ptr_value(m_string_ascii("BYTES_PER_ELEMENT")),
                                   0);
                /* node: only the Uint8Array prototype carries the
                 * base64/hex members (own-key order matches node's:
                 * constructor, BYTES_PER_ELEMENT, then the four) */
                if (strcmp(kProtos[pi].globalName, "Uint8Array") == 0) {
                    static const char* const kU8MethOrder[] = {
                        "toBase64", "setFromBase64", "toHex", "setFromHex",
                    };
                    for (uint32_t uk = 0;
                         uk < sizeof kU8MethOrder / sizeof kU8MethOrder[0];
                         uk++) {
                        int seg = native_in_segment(MREG_UINT8_METHODS,
                                                    kU8MethOrder[uk]);
                        if (seg < 0)
                            m_fatal("internal: Uint8Array method %s missing",
                                    kU8MethOrder[uk]);
                        MFn* umfn = m_native_fn_at_impl(vm, (uint32_t)seg);
                        umfn->name = kU8MethOrder[uk];
                        MValue umKey = m_ptr_value(m_string_ascii(kU8MethOrder[uk]));
                        m_object_set(proto, umKey, m_fn_value(umfn));
                        m_object_set_attrs(proto, umKey,
                                           MP_WRITABLE | MP_CONFIGURABLE);
                    }
                }
                proto->proto = sTaSharedProto;
                if (p) p->fnProto = m_fn_value(sTaIntrinsic);
            } else {
            uint32_t n;
            const MNativeEntry* ents = m_registry_table(kProtos[pi].seg, &n);
            /* node's own-name order: the prototype plants constructor
             * first (an overwrite re-uses the slot), then the methods —
             * getOwnPropertyNames is byte-pinned (node:
             * ["constructor","deref"]) */
            m_object_set(proto, m_ptr_value(m_string_ascii("constructor")),
                         m_fn_value(nsFn));
            m_object_set_attrs(
                proto, m_ptr_value(m_string_ascii("constructor")),
                MP_WRITABLE | MP_CONFIGURABLE); /*  non-enum */
            /* node's accessor order: constructor, then the figure
             * accessors, then the methods */
            if (strcmp(kProtos[pi].globalName, "ArrayBuffer") == 0) {
                static const char* kAbGetters[2] = { "byteLength",
                                                     "detached" };
                for (int g = 0; g < 2; g++) {
                    MFn* gfn = m_native_fn_at_impl(vm, sSegOff[MREG_AB_GETTERS] +
                                                       (uint32_t)g);
                    m_object_set_accessor_attrs(proto,
                        m_ptr_value(m_string_ascii(kAbGetters[g])),
                        m_fn_value(gfn), M_UNDEFINED, MP_CONFIGURABLE);
                }
            }
            if (strcmp(kProtos[pi].globalName, "DataView") == 0) {
                static const char* kDvGetters[3] = {
                    "buffer", "byteLength", "byteOffset",
                };
                for (int g = 0; g < 3; g++) {
                    MFn* gfn = m_native_fn_at_impl(vm,
                        sSegOff[MREG_DV_GETTERS] + (uint32_t)g);
                    m_object_set_accessor_attrs(proto,
                        m_ptr_value(m_string_ascii(kDvGetters[g])),
                        m_fn_value(gfn), M_UNDEFINED, MP_CONFIGURABLE);
                }
            }
            for (uint32_t k = 0; k < n; k++) {
                /* the spec size accessor planted in node's
                 * own-key order (Map: keys,size,values…; Set:
                 * isDisjointFrom,size,…) — {get, set:undefined,
                 * e:false, c:true} per spec 24.1.3.1/24.2.3.1 */
                if ((strcmp(kProtos[pi].globalName, "Map") == 0 &&
                     strcmp(ents[k].name, "values") == 0) ||
                    (strcmp(kProtos[pi].globalName, "Set") == 0 &&
                     strcmp(ents[k].name, "symmetricDifference") == 0)) {
                    int isMap = kProtos[pi].globalName[0] == 'M';
                    MFn* gfn = m_native_fn_at_impl(vm,
                        sSegOff[MREG_CONTAINER_SIZE_GETTERS] +
                        (uint32_t)(isMap ? 0 : 1));
                    gfn->name = "get size";
                    m_object_set_accessor_attrs(proto,
                        m_ptr_value(m_string_ascii("size")),
                        m_fn_value(gfn), M_UNDEFINED, MP_CONFIGURABLE);
                }
                MFn* fn = m_native_fn_at_impl(vm,
                                              sSegOff[kProtos[pi].seg] + k);
                fn->name = ents[k].name;
                MValue mkey = m_ptr_value(m_string_ascii(ents[k].name));
                m_object_set(proto, mkey, m_fn_value(fn));
                /* prototype members are non-enumerable in node
                 * (push/pop/… never surface in for-in); the chain now
                 * flows through, so enumerable plants would leak */
                m_object_set_attrs(proto, mkey,
                                   MP_WRITABLE | MP_CONFIGURABLE);
            }
            /* the kind-proto chains close on the canonical
             * Object.prototype (node: Object.getPrototypeOf(
             * Set.prototype) === Object.prototype; the receiver-arm
             * fallbacks resolve the same identities as before) */
            proto->proto = m_object_proto_object();
            }
            /* the byte-view kinds carry their own bracket row (node
             * plants @@toStringTag on ArrayBuffer.prototype and
             * DataView.prototype; the typed-array kinds print undefined
             * there in both engines — node's tags ride the %TypedArray%
             * brand-check accessor on the intrinsic's shared prototype,
             * which mikro now ships) */
            if (strcmp(kProtos[pi].globalName, "ArrayBuffer") == 0 ||
                strcmp(kProtos[pi].globalName, "DataView") == 0) {
                int si = host_global_index("Symbol");
                if (si >= 0 && m_is_fn(vm->globals[si])) {
                    FnProp* sp = fnprops_find(m_as_fn(vm->globals[si]));
                    MValue* tag = sp && sp->props
                        ? m_object_find(sp->props, m_ptr_value(m_string_ascii("toStringTag")))
                        : NULL;
                    if (tag && m_is_sym(*tag)) {
                        m_object_set(proto, *tag,
                                     m_ptr_value(m_string_new(kProtos[pi].globalName,
                                                 (uint32_t)strlen(kProtos[pi].globalName))));
                        m_object_set_attrs(proto, *tag, MP_CONFIGURABLE);
                        /* node: writable false, enumerable false, configurable true */
                    }
                }
            }
            /* the primitive-kind prototypes are wrappers
             * (spec: %String.prototype% is a String object whose value is
             * "") — == and valueOf ride the primv slot; Array.prototype
             * owns its length, 0, {w:false,e:false,c:false} (Sputnik
             * S15.4.4_A1) */
            if (strcmp(kProtos[pi].globalName, "String") == 0)
                m_object_set(proto, m_ptr_value(m_wrapper_prim_key()),
                             m_ptr_value(m_string_new("", 0)));
            else if (strcmp(kProtos[pi].globalName, "Number") == 0)
                m_object_set(proto, m_ptr_value(m_wrapper_prim_key()),
                             m_number_value(0));
            else if (strcmp(kProtos[pi].globalName, "Boolean") == 0)
                m_object_set(proto, m_ptr_value(m_wrapper_prim_key()),
                             M_FALSE);
            else if (strcmp(kProtos[pi].globalName, "Array") == 0) {
                m_object_set(proto, m_ptr_value(m_string_ascii("length")),
                             m_number_value(0));
                /* spec: %Array.prototype%.length is {value: 0,
                 * writable: true, enumerable: false, configurable:
                 * false} */
                m_object_set_attrs(proto, m_ptr_value(m_string_ascii("length")),
                                   MP_WRITABLE);
            }
            /* the kind-prototype @@toStringTag plants (node's own
             * list; ArrayBuffer/DataView ride the block above) — the tag
             * keys are the well-known identities (planted under string
             * keys "toStringTag" in the Symbol global's props) */
            {
                static const struct { const char* g; const char* tag; }
                kProtoTags[] = {
                    {"Map", "Map"}, {"Set", "Set"},
                    {"WeakMap", "WeakMap"}, {"WeakSet", "WeakSet"},
                    {"Promise", "Promise"},
                };
                for (uint32_t ti = 0; ti < sizeof kProtoTags / sizeof kProtoTags[0]; ti++) {
                    if (strcmp(kProtos[pi].globalName, kProtoTags[ti].g) != 0)
                        continue;
                    int si = host_global_index("Symbol");
                    if (si < 0 || !m_is_fn(vm->globals[si])) break;
                    FnProp* sp = fnprops_find(m_as_fn(vm->globals[si]));
                    MValue* tag = sp && sp->props
                        ? m_object_find(sp->props,
                                        m_ptr_value(m_string_ascii("toStringTag")))
                        : NULL;
                    if (tag && m_is_sym(*tag)) {
                        m_object_set(proto, *tag,
                                     m_ptr_value(m_string_new(kProtoTags[ti].tag,
                                                              (uint32_t)strlen(kProtoTags[ti].tag))));
                        m_object_set_attrs(proto, *tag, MP_CONFIGURABLE);
                    }
                }
            }
            p->proto = proto;
            if (p->props)
                m_object_set(p->props,
                             m_ptr_value(m_string_ascii("prototype")),
                             m_obj_value(proto));
        }
    }
    /* the intrinsic @@iterator — Array, Set,
     * Map and String protos gain the boot Symbol.iterator value —
     * `({})[Symbol.iterator] ...` reads the same symbol users code
     * against. The four symbol-iterator natives live in
     * MREG_ITER_BUILTINS at offsets 0/2/4/6 (each kind pairs with its
     * own next at +1). */
    {
        static const struct { const char* globalName; uint32_t off; }
        kIterFns[] = {
            {"Array", 0}, {"Set", 2}, {"Map", 4}, {"String", 6},
        };
        /* init-time reads go straight to vm->globals[] — vm->nGlobals
         * is still 0 here (the ctor sets it after init_runtime) */
        int gi = host_global_index("Symbol");
        MValue sv = gi >= 0 ? vm->globals[gi] : M_UNDEFINED;
        MValue iterSym = M_UNDEFINED;
        if (m_is_fn(sv)) {
            FnProp* fp = fnprops_find(m_as_fn(sv));
            if (fp && fp->props)
                iterSym = m_object_get(fp->props,
                            m_ptr_value(m_string_ascii("iterator")));
        }
        if (m_is_sym(iterSym)) {
            for (size_t i = 0; i < sizeof kIterFns / sizeof kIterFns[0]; i++) {
                int fgi = host_global_index(kIterFns[i].globalName);
                MValue fv = fgi >= 0 ? vm->globals[fgi] : M_UNDEFINED;
                if (!m_is_fn(fv)) continue;
                FnProp* fp = fnprops_find(m_as_fn(fv));
                if (!fp || !fp->proto) continue;
                MFn* sfn = m_native_fn_at(
                    vm, sSegOff[MREG_ITER_BUILTINS] +
                                kIterFns[i].off);
                /* spec: String.prototype[Symbol.iterator] is a unique
                 * fn named "[Symbol.iterator]" (Array/Set/Map alias
                 * their values/entries — those keep their names) */
                if (kIterFns[i].off == 6) sfn->name = "[Symbol.iterator]";
                m_object_set(fp->proto, iterSym, m_fn_value(sfn));
                m_object_set_attrs(fp->proto, iterSym,
                                   MP_WRITABLE | MP_CONFIGURABLE);
            }
            /* node's identity laws for the container
             * faces — Set.prototype.keys === values === @@iterator,
             * Map.prototype[@@iterator] === entries. The table rows
             * mint distinct native fns; the alias pass makes the
             * shared-object law byte-true (probed: node 26). */
            {
                static const struct {
                    const char* globalName;
                    const char* from;    /* the canonical fn */
                    const char* alias;   /* the named alias, "" = none */
                    int iterToo;         /* alias the @@iterator too */
                } kIterAliases[] = {
                    {"Set", "values", "keys", 0},
                    {"Set", "values", "", 1},
                    {"Map", "entries", "", 1},
                    {"Array", "values", "", 1},
                };
                for (size_t i = 0;
                     i < sizeof kIterAliases / sizeof kIterAliases[0]; i++) {
                    int fgi = host_global_index(kIterAliases[i].globalName);
                    MValue fv = fgi >= 0 ? vm->globals[fgi] : M_UNDEFINED;
                    if (!m_is_fn(fv)) continue;
                    FnProp* fp = fnprops_find(m_as_fn(fv));
                    if (!fp || !fp->proto) continue;
                    MValue canon = m_object_get(
                        fp->proto,
                        m_ptr_value(m_string_ascii(kIterAliases[i].from)));
                    if (!m_is_fn(canon)) continue;
                    if (kIterAliases[i].alias[0])
                        m_object_set(
                            fp->proto,
                            m_ptr_value(m_string_ascii(kIterAliases[i].alias)),
                            canon);
                    if (kIterAliases[i].iterToo) {
                        m_object_set(fp->proto, iterSym, canon);
                        m_object_set_attrs(fp->proto, iterSym,
                                           MP_WRITABLE | MP_CONFIGURABLE);
                    }
                }
                /* boot capture after every @@iterator write settles
                 * (the identity aliases replace the planted values):
                 * the destructuring fast lens compares against these
                 * exact values */
                for (size_t i = 0; i < 2; i++) {
                    const char* gn = i == 0 ? "Array" : "String";
                    int fgi = host_global_index(gn);
                    MValue fv = fgi >= 0 ? vm->globals[fgi] : M_UNDEFINED;
                    if (!m_is_fn(fv)) continue;
                    FnProp* fp = fnprops_find(m_as_fn(fv));
                    if (!fp || !fp->proto) continue;
                    MValue v = m_object_get(fp->proto, iterSym);
                    if (i == 0) sBootArrIter = v; else sBootStrIter = v;
                }
            }
            /* the one shared Generator prototype — every face
             * object chains here (next/return/throw/@@iterator), so the
             * method identities are shared and face own-name sets are
             * empty (node-true). toStringTag via the boot symbol */
            MObject* gp = m_object_new();
            uint32_t gs = sSegOff[MREG_GEN_METHODS];
            m_object_set(gp, m_ptr_value(m_string_new("next", 4)),
                         m_fn_value(m_native_fn_at(vm, gs + 0)));
            m_object_set_attrs(gp, m_ptr_value(m_string_new("next", 4)),
                               MP_WRITABLE | MP_CONFIGURABLE);
            m_object_set(gp, m_ptr_value(m_string_new("return", 6)),
                         m_fn_value(m_native_fn_at(vm, gs + 1)));
            m_object_set_attrs(gp, m_ptr_value(m_string_new("return", 6)),
                               MP_WRITABLE | MP_CONFIGURABLE);
            m_object_set(gp, m_ptr_value(m_string_new("throw", 5)),
                         m_fn_value(m_native_fn_at(vm, gs + 2)));
            m_object_set_attrs(gp, m_ptr_value(m_string_new("throw", 5)),
                               MP_WRITABLE | MP_CONFIGURABLE);
            m_object_set(gp, iterSym,
                         m_fn_value(m_native_fn_at(vm, gs + 3)));
            m_object_set_attrs(gp, iterSym,
                               MP_WRITABLE | MP_CONFIGURABLE);
            MValue tagSym = M_UNDEFINED;
            if (m_is_fn(sv)) {
                FnProp* sfp = fnprops_find(m_as_fn(sv));
                if (sfp && sfp->props)
                    tagSym = m_object_get(
                        sfp->props,
                        m_ptr_value(m_string_new("toStringTag", 11)));
            }
            if (m_is_sym(tagSym)) {
                m_object_set(gp, tagSym,
                             m_ptr_value(m_string_new("Generator", 9)));
                m_object_set_attrs(gp, tagSym, MP_CONFIGURABLE);
            }
            /* the shared face natives carry the spec member names —
             * node's generators print next/return/throw for the own
             * methods (and the self fns print "[Symbol.iterator]"/
             * "[Symbol.asyncIterator]") */
            {
                const char* const kGenNames[8] = {
                    "next", "return", "throw", "[Symbol.iterator]",
                    "next", "return", "throw", "[Symbol.asyncIterator]",
                };
                for (int ri = 0; ri < 8; ri++) {
                    MFn* rfn = m_native_fn_at(vm, gs + (uint32_t)ri);
                    if (rfn) rfn->name = kGenNames[ri];
                }
            }
            vm->genProto = gp;
            /* the one shared async prototype — the four
             * a-natives plus the tag. The wellknown lookup for the
             * asyncIterator symbol mirrors iterSym's resolution above.
             * spec: %AsyncGeneratorPrototype% does not own its own
             * %Symbol.asyncIterator% — it inherits it from
             * %AsyncIteratorPrototype% (minted below) */
            MObject* ap = m_object_new();
            MValue aiSym = M_UNDEFINED;
            if (m_is_fn(sv)) {
                FnProp* afp = fnprops_find(m_as_fn(sv));
                if (afp && afp->props)
                    aiSym = m_object_get(
                        afp->props,
                        m_ptr_value(m_string_new("asyncIterator", 13)));
            }
            m_object_set(ap, m_ptr_value(m_string_new("next", 4)),
                         m_fn_value(m_native_fn_at(vm, gs + 4)));
            m_object_set_attrs(ap, m_ptr_value(m_string_new("next", 4)),
                               MP_WRITABLE | MP_CONFIGURABLE);
            m_object_set(ap, m_ptr_value(m_string_new("return", 6)),
                         m_fn_value(m_native_fn_at(vm, gs + 5)));
            m_object_set_attrs(ap, m_ptr_value(m_string_new("return", 6)),
                               MP_WRITABLE | MP_CONFIGURABLE);
            m_object_set(ap, m_ptr_value(m_string_new("throw", 5)),
                         m_fn_value(m_native_fn_at(vm, gs + 6)));
            m_object_set_attrs(ap, m_ptr_value(m_string_new("throw", 5)),
                               MP_WRITABLE | MP_CONFIGURABLE);
            /* %AsyncIteratorPrototype% (ES2026: %AsyncGeneratorPrototype%'s
             * parent) — an ordinary object owning only Symbol.asyncIterator
             * (mikro's sync-return self native; length 0, name
             * "[Symbol.asyncIterator]", w:true e:false c:true — node probe),
             * chained to the canonical Object.prototype */
            MObject* aip = m_object_new();
            aip->proto = m_object_proto_object();
            if (m_is_sym(aiSym)) {
                m_object_set(aip, aiSym,
                             m_fn_value(m_native_fn_at(vm, gs + 7)));
                m_object_set_attrs(aip, aiSym,
                                   MP_WRITABLE | MP_CONFIGURABLE);
            }
            sAsyncIteratorBaseProto = aip;
            if (m_is_fn(sv)) {
                FnProp* afp = fnprops_find(m_as_fn(sv));
                if (afp && afp->props) {
                    MValue aTag = m_object_get(
                        afp->props,
                        m_ptr_value(m_string_new("toStringTag", 11)));
                    if (m_is_sym(aTag)) {
                        m_object_set(ap, aTag,
                                     m_ptr_value(m_string_new(
                                         "AsyncGenerator", 14)));
                        m_object_set_attrs(ap, aTag, MP_CONFIGURABLE);
                    }
                }
            }
            vm->agenProto = ap;
            if (sAsyncIteratorBaseProto)
                vm->agenProto->proto = sAsyncIteratorBaseProto;
        }
        /* — the internal Function stratum. fpFn: callable,
         * returns undefined, not constructable; its [[Prototype]] is
         * the canonical %Object.prototype% carrier (node probe). fFn
         * (%Function%) is minted internal-only — never exposed as a
         * global — so intrinsic-identity links exist (%Function%.prototype
         * === fpFn; the family ctors' [[Prototype]]) while the eval
         * family stays refused: call and construct on fFn and on the
         * family ctors throw TypeError from native_stratum_fn_refused.
         * Family prototype objects are ordinary objects (typeof
         * "object", not callable) carrying only constructor (+ prototype
         * for the generator flavors); their [[Prototype]] is fpFn,
         * represented as the hidden fn-typed own "__proto__" slot — the
         * same representation OP_SET_OBJ_PROTO plants for {__proto__: fn}
         * (MObject proto slots are MObject-typed only). The slot is
         * filtered from the gOPN/gOPD plain paths (it is wiring, not an
         * own property). */
        {
            uint32_t fpBase = sSegOff[MREG_FN_STRATUM];
            MObject* objProto = m_object_proto_object();
            MValue klen = m_ptr_value(m_string_new("length", 6));
            MValue kname = m_ptr_value(m_string_new("name", 4));
            MValue kctor = m_ptr_value(m_string_new("constructor", 11));
            MValue kproto = m_ptr_value(m_string_new("prototype", 9));
            MValue kapply = m_ptr_value(m_string_new("apply", 5));
            MValue kcall = m_ptr_value(m_string_new("call", 4));
            MValue kbind = m_ptr_value(m_string_new("bind", 4));
            MValue ktoString = m_ptr_value(m_string_new("toString", 8));
            MValue kargs = m_ptr_value(m_string_new("arguments", 9));
            MValue kcaller = m_ptr_value(m_string_new("caller", 6));
            MValue kwire = m_ptr_value(m_string_new("__proto__", 9));

            /* — %Function.prototype% (fpFn). The props are planted
             * after fFn exists so the constructor slot sits between
             * name and apply in [[OwnPropertyKeys]] order. */
            MFn* fpFn = m_native_fn_at_impl(vm, fpBase + 0);
            FnProp* pFP = m_fnprops_attach(vm, fpFn);
            pFP->proto = objProto;
            pFP->fnProto = m_obj_value(objProto); /* no self-loop */
            pFP->props = m_object_new();
            MObject* fpProps = pFP->props;

            /* — %Function% (fFn) — minted, never exposed. Its own
             * [[Prototype]] is fpFn; its .prototype is fpFn
             * (Function.prototype === %Function.prototype%). */
            MFn* fFn = m_native_fn_at_impl(vm, fpBase + 1);
            fFn->name = "Function";
            FnProp* pF = m_fnprops_attach(vm, fFn);
            pF->proto = NULL;              /* fn arm consults fnProto */
            pF->fnProto = m_fn_value(fpFn);
            pF->props = m_object_new();
            m_object_set(pF->props, klen, m_number_value(1));
            m_object_set_attrs(pF->props, klen, MP_CONFIGURABLE);
            m_object_set(pF->props, kname,
                         m_ptr_value(m_string_new("Function", 8)));
            m_object_set_attrs(pF->props, kname, 0);
            m_object_set(pF->props, kproto, m_fn_value(fpFn));
            m_object_set_attrs(pF->props, kproto, 0);
            /* fpFn.constructor === %Function% (spec): the fpFn props
             * are planted below in [[OwnPropertyKeys]] order */
            {
                m_object_set(fpProps, klen, m_number_value(0));
                m_object_set_attrs(fpProps, klen, MP_CONFIGURABLE);
                m_object_set(fpProps, kname,
                             m_ptr_value(m_string_new("", 0)));
                m_object_set_attrs(fpProps, kname, MP_CONFIGURABLE);
                m_object_set(fpProps, kctor, m_fn_value(fFn));
                m_object_set_attrs(fpProps, kctor,
                                   MP_WRITABLE | MP_CONFIGURABLE);
                m_object_set(fpProps, kapply,
                             m_fn_value(m_native_fn_at_impl(vm,
                                 sSegOff[MREG_FN_BASE] + 2)));
                m_object_set_attrs(fpProps, kapply,
                                   MP_WRITABLE | MP_CONFIGURABLE);
                m_object_set(fpProps, kbind,
                             m_fn_value(m_native_fn_at_impl(vm,
                                 sSegOff[MREG_FN_BASE] + 0)));
                m_object_set_attrs(fpProps, kbind,
                                   MP_WRITABLE | MP_CONFIGURABLE);
                m_object_set(fpProps, kcall,
                             m_fn_value(m_native_fn_at_impl(vm,
                                 sSegOff[MREG_FN_BASE] + 1)));
                m_object_set_attrs(fpProps, kcall,
                                   MP_WRITABLE | MP_CONFIGURABLE);
                m_object_set(fpProps, ktoString,
                             m_fn_value(m_native_fn_at_impl(vm,
                                 sSegOff[MREG_FN_TOSTRING])));
                m_object_set_attrs(fpProps, ktoString,
                                   MP_WRITABLE | MP_CONFIGURABLE);
                MFn* thr = m_native_fn_at_impl(vm, fpBase + 2);
                m_object_set_accessor_attrs(fpProps, kargs,
                                            m_fn_value(thr), m_fn_value(thr),
                                            MP_CONFIGURABLE);
                m_object_set_accessor_attrs(fpProps, kcaller,
                                            m_fn_value(thr), m_fn_value(thr),
                                            MP_CONFIGURABLE);
            }
            vm->fnStratumFP = fpFn;

            /* — the family prototype objects (ordinary, non-callable).
             * gen/asyncGen own: prototype (nc nc nc) + constructor
             * (w nc c); asyncFn owns: constructor only. %Generator%-
             * flavor .prototype is the shared generator-instance proto. */
            MObject* genFNP = m_object_new();
            MObject* asyncFNP = m_object_new();
            MObject* asyncGenFNP = m_object_new();
            for (int i = 0; i < 3; i++) {
                MObject* o = i == 0 ? genFNP : i == 1 ? asyncFNP
                                                        : asyncGenFNP;
                m_object_set(o, kwire, m_fn_value(fpFn));
                m_object_set_attrs(o, kwire, MP_PROTO_SLOT); /* nc, non-enum + the fn-proto marker */
            }
            /* gOPN order (node probe): prototype, constructor */
            m_object_set(genFNP, kproto, m_obj_value(vm->genProto));
            m_object_set_attrs(genFNP, kproto, MP_CONFIGURABLE);
            m_object_set(genFNP, kctor, M_UNDEFINED); /* filled below */
            m_object_set(asyncGenFNP, kproto, m_obj_value(vm->agenProto));
            m_object_set_attrs(asyncGenFNP, kproto, MP_CONFIGURABLE);
            m_object_set(asyncGenFNP, kctor, M_UNDEFINED);
            /* asyncFNP: constructor only (planted below) */

            /* — the family constructor intrinsics (internal). Their
             * [[Prototype]] is %Function% (node probe: getProto(GF) ===
             * %Function%). */
            for (int i = 0; i < 3; i++) {
                MFn* m = m_native_fn_at_impl(vm, fpBase + 3 + (uint32_t)i);
                const char* nm = i == 0 ? "GeneratorFunction"
                                        : i == 1 ? "AsyncFunction"
                                                 : "AsyncGeneratorFunction";
                MObject* protoObj = i == 0 ? genFNP
                                  : i == 1 ? asyncFNP
                                            : asyncGenFNP;
                FnProp* p = m_fnprops_attach(vm, m);
                p->proto = protoObj;      /* instanceof target */
                p->fnProto = m_fn_value(fFn); /* node probe */
                p->props = m_object_new();
                m_object_set(p->props, klen, m_number_value(1));
                m_object_set_attrs(p->props, klen, MP_CONFIGURABLE);
                m_object_set(p->props, kname,
                             m_ptr_value(m_string_new(nm,
                                               (uint32_t)strlen(nm))));
                m_object_set_attrs(p->props, kname, MP_CONFIGURABLE);
                m_object_set(p->props, kproto, m_obj_value(protoObj));
                m_object_set_attrs(p->props, kproto, 0);
                /* the family proto object's constructor own: w nc c (node) */
                m_object_set(protoObj, kctor, m_fn_value(m));
                m_object_set_attrs(protoObj, kctor, MP_CONFIGURABLE);
            }
            /* — the family prototypes' @@toStringTag owns (node probe:
             * "GeneratorFunction" / "AsyncFunction" /
             * "AsyncGeneratorFunction") */
            {
                int symGi = host_global_index("Symbol");
                MValue tagSym = M_UNDEFINED;
                if (symGi >= 0 && m_is_fn(vm->globals[symGi])) {
                    FnProp* sfp = fnprops_find(m_as_fn(vm->globals[symGi]));
                    if (sfp && sfp->props)
                        tagSym = m_object_get(sfp->props,
                            m_ptr_value(m_string_new("toStringTag", 11)));
                }
                if (m_is_sym(tagSym)) {
                    static const char* const kTags[] = {
                        "GeneratorFunction", "AsyncFunction",
                        "AsyncGeneratorFunction"};
                    MObject* fps[] = {genFNP, asyncFNP, asyncGenFNP};
                    for (int i = 0; i < 3; i++) {
                        m_object_set(fps[i], tagSym,
                                     m_ptr_value(m_string_new(kTags[i],
                                         (uint32_t)strlen(kTags[i]))));
                        m_object_set_attrs(fps[i], tagSym,
                                           MP_CONFIGURABLE);
                    }
                }
            }
            vm->genFnProto = genFNP;
            vm->asyncFnProto = asyncFNP;
            vm->asyncGenFnProto = asyncGenFNP;
            /* spec 27.5.1.1 / 27.9.1.1: the shared %GeneratorPrototype%
             * / %AsyncGeneratorPrototype% own constructor → the family
             * prototype objects (writable:false, enumerable:false,
             * configurable:true) */
            m_object_set(vm->genProto, kctor, m_obj_value(genFNP));
            m_object_set_attrs(vm->genProto, kctor, MP_CONFIGURABLE);
            m_object_set(vm->agenProto, kctor, m_obj_value(asyncGenFNP));
            m_object_set_attrs(vm->agenProto, kctor, MP_CONFIGURABLE);
            /* the two pre-planted M_NULL intrinsic links flip to fpFn */
            {
                FnProp* it = fnprops_find(m_native_fn_at_impl(vm,
                    sSegOff[MREG_ITERATOR]));
                if (it) it->fnProto = m_fn_value(fpFn);
                FnProp* ta = fnprops_find(m_native_fn_at_impl(vm,
                    sSegOff[MREG_TA_INTRINSIC]));
                if (ta) ta->fnProto = m_fn_value(fpFn);
            }
        }
        /* the two weak faces' @@toStringTag plants — String(wr)
         * reads "[object WeakRef]" through the generic consult (the
         * generator tags' exact pattern, one boot-symbol lookup) */
        {
            static const struct { const char* g; const char* tag; }
            kWeakTags[] = {
                {"WeakRef", "WeakRef"},
                {"FinalizationRegistry", "FinalizationRegistry"},
            };
            if (m_is_fn(sv)) {
                FnProp* tfp = fnprops_find(m_as_fn(sv));
                if (tfp && tfp->props) {
                    MValue tSym = m_object_get(
                        tfp->props,
                        m_ptr_value(m_string_new("toStringTag", 11)));
                    if (m_is_sym(tSym)) {
                        for (size_t i = 0;
                             i < sizeof kWeakTags / sizeof kWeakTags[0];
                             i++) {
                            int wgi = host_global_index(kWeakTags[i].g);
                            if (wgi < 0 || !m_is_fn(vm->globals[wgi]))
                                continue;
                            FnProp* wfp = fnprops_find(
                                m_as_fn(vm->globals[wgi]));
                            if (!wfp || !wfp->proto) continue;
                            m_object_set(wfp->proto, tSym,
                                         m_ptr_value(m_string_ascii(
                                             kWeakTags[i].tag)));
                            m_object_set_attrs(wfp->proto, tSym,
                                               MP_CONFIGURABLE);
                        }
                    }
                }
            }
        }
    }
    /* Object.prototype: a canonical empty object, stable across reads —
     * the identity anchor for `getPrototypeOf(x) === Object.prototype` */
    for (uint32_t i = 0; i < nGlobals; i++)
        if (strcmp(g[i].name, "Object") == 0 &&
            (m_is_obj(vm->globals[i]) || m_is_fn(vm->globals[i]))) {
            /* one canonical — the ctor-global pass already
             * minted the carrier while building the Object global; the
             * gen/agen/weak chains close on the same
             * identity every plain literal now chains to (node: a
             * generator face instanceofs Object like everything else) */
            MObject* protoObj = m_object_proto_object();
            if (!protoObj) continue;
            /* object globals (never today — the Object global is an
             * fn) own their "prototype" here; the fn case was planted
             * in the ctor pass (p->proto == protoObj, and its own
             * props["prototype"] rides that) */
            if (m_is_obj(vm->globals[i]))
                m_object_set(m_as_obj(vm->globals[i]),
                             m_ptr_value(m_string_new("prototype", 9)),
                             m_obj_value(protoObj));
            /* the sync generator face's chain closes on the canonical
             * Object.prototype through %Iterator.prototype% (ES2025:
             * node's getPrototypeOf(%GeneratorPrototype%) ===
             * %Iterator.prototype% — a sync generator is an Iterator);
             * the async face keeps the direct link (mikro ships no
             * %AsyncIteratorPrototype% — node's chain has it there) */
            if (vm->genProto) vm->genProto->proto = iter_base_proto_create(vm);
            /* the async face closes on Object.prototype through
             * %AsyncIteratorPrototype% (node: getPrototypeOf(
             * getPrototypeOf(asyncGenerator)) === %AsyncIteratorPrototype%) */
            if (vm->agenProto)
                vm->agenProto->proto = sAsyncIteratorBaseProto
                    ? sAsyncIteratorBaseProto
                    : protoObj;
            /* the WeakRef and FinalizationRegistry prototype
             * chains close on it too (the same node-true law) —
             * resolved through the namespace fns' planted protos */
            {
                static const char* kWeakNs[] = {
                    "WeakRef", "FinalizationRegistry",
                };
                for (size_t i = 0;
                     i < sizeof kWeakNs / sizeof kWeakNs[0]; i++) {
                    int wgi = host_global_index(kWeakNs[i]);
                    if (wgi < 0 || !m_is_fn(vm->globals[wgi])) continue;
                    FnProp* wfp = fnprops_find(m_as_fn(vm->globals[wgi]));
                    if (wfp && wfp->proto) wfp->proto->proto = protoObj;
                }
            }
        }
    /* process.pid + process.env + the EventEmitter surface are runtime
     * values — patched after materialization. env is a startup snapshot
     * (deviates from Node's live view; documented in the profile). */
    extern char** environ; /* POSIX; not declared by unistd with -std=c11 */
    for (uint32_t i = 0; i < nGlobals; i++)
        if (strcmp(g[i].name, "process") == 0 && m_is_obj(vm->globals[i])) {
            MString* pidName = m_string_new("pid", 3);
            m_object_set(m_as_obj(vm->globals[i]), m_ptr_value(pidName),
                         m_number_value((double)getpid()));
            {
                /* process.platform/arch/version/versions/ppid/argv0 —
                 * boot constants; the OS truth, not the compile target.
                 * Before this tier these read undefined — a silent
                 * wrong-branch bug for any code switching on them. */
#if defined(__APPLE__)
                const char* pf = "darwin";
#elif defined(__linux__)
                const char* pf = "linux";
#else
                const char* pf = "unknown";
#endif
#if defined(__aarch64__) || defined(__arm64__)
                const char* ar = "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
                const char* ar = "x64";
#else
                const char* ar = "unknown";
#endif
                m_object_set(m_as_obj(vm->globals[i]),
                             m_ptr_value(m_string_new("platform", 8)),
                             m_ptr_value(m_string_new(pf, (uint32_t)strlen(pf))));
                m_object_set(m_as_obj(vm->globals[i]),
                             m_ptr_value(m_string_new("arch", 4)),
                             m_ptr_value(m_string_new(ar, (uint32_t)strlen(ar))));
                m_object_set(m_as_obj(vm->globals[i]),
                             m_ptr_value(m_string_new("version", 7)),
                             m_ptr_value(m_string_new("v" MIKRO_VERSION,
                                                      1 + (uint32_t)strlen(MIKRO_VERSION))));
                m_object_set(m_as_obj(vm->globals[i]),
                             m_ptr_value(m_string_new("ppid", 4)),
                             m_number_value((double)getppid()));
                {
                    int na = m_script_argc();
                    const char* a0 = na > 0 ? m_script_arg(0) : "mikro";
                    m_object_set(m_as_obj(vm->globals[i]),
                                 m_ptr_value(m_string_new("argv0", 5)),
                                 m_ptr_value(m_string_new(a0, (uint32_t)strlen(a0))));
                }
                {
                    /* versions: node's shape, honestly scoped — mikro's
                     * own version only; no fake node/v8/openssl numbers */
                    MObject* vers = m_object_new();
                    m_object_set(vers,
                                 m_ptr_value(m_string_new("mikro", 5)),
                                 m_ptr_value(m_string_new(MIKRO_VERSION,
                                                          (uint32_t)strlen(MIKRO_VERSION))));
                    m_object_set(m_as_obj(vm->globals[i]),
                                 m_ptr_value(m_string_new("versions", 8)),
                                 m_obj_value(vers));
                }
            }
            {
                /* process.execPath — the resolved own binary (the
                 * same law the spawnSelf re-exec resolve uses; a
                 * boot-time constant). Undefined when unresolvable. */
                char selfpath[PATH_MAX];
                if (host_self_path(selfpath, sizeof(selfpath)) == 0) {
                    MString* epName = m_string_new("execPath", 8);
                    m_object_set(m_as_obj(vm->globals[i]), m_ptr_value(epName),
                                 m_ptr_value(m_string_new(selfpath, (uint32_t)strlen(selfpath))));
                }
            }
            {
                /* (the mikrolog census): process.stdout/stderr —
                 * the { write(s) } objects (verbatim writes, a flush
                 * each; the packages echo their output through them);
                 * the write fns come from the hidden streams segment
                 * and never appear as process own names */
                static const struct { const char* name; int off; } kStreams[] = {
                    {"stdout", 0}, {"stderr", 1},
                };
                for (uint32_t s = 0;
                     s < sizeof kStreams / sizeof kStreams[0]; s++) {
                    uint32_t base = m_registry_offset(
                        MREG_PROCESS_STREAMS, (uint32_t)kStreams[s].off);
                    MFn* fn = m_native_fn_at(vm, base);
                    m_native_fn_set_name(fn, "write");
                    MObject* streamObj = m_object_new();
                    m_object_set(streamObj,
                                 m_ptr_value(m_string_new("write", 5)),
                                 m_fn_value(fn));
                    m_object_set(m_as_obj(vm->globals[i]),
                                 m_ptr_value(m_string_new(
                                     kStreams[s].name,
                                     (uint32_t)strlen(kStreams[s].name))),
                                 m_obj_value(streamObj));
                }
                /* process.stdin — the one stdin object (an emitter +
                 * setEncoding/pause/resume); created once per process,
                 * shared by the global and the readline tier */
                m_object_set(m_as_obj(vm->globals[i]),
                             m_ptr_value(m_string_new("stdin", 5)),
                             m_stdin_object_new(vm));
            }
            {
                /* process.argv — [runtime, bundle, ...args] */
                MArray* argvArr = m_array_new();
                int na = m_script_argc();
                for (int i = 0; i < na; i++) {
                    const char* a = m_script_arg(i);
                    m_array_set(argvArr, (uint32_t)i,
                                m_ptr_value(m_string_new(a, (uint32_t)strlen(a))));
                }
                m_object_set(m_as_obj(vm->globals[i]),
                             m_ptr_value(m_string_new("argv", 4)),
                             m_arr_value(argvArr));
            }
            MObject* env = m_object_new();
            if (environ)
                for (char** e = environ; *e; e++) {
                    const char* eq = strchr(*e, '=');
                    if (!eq) continue;
                    uint32_t nlen = (uint32_t)(eq - *e);
                    uint32_t vlen = (uint32_t)strlen(eq + 1);
                    m_object_set(env, m_ptr_value(m_string_new(*e, nlen)),
                                 m_ptr_value(m_string_new(eq + 1, vlen)));
                }
            m_object_set(m_as_obj(vm->globals[i]),
                         m_ptr_value(m_string_new("env", 3)),
                         m_obj_value(env));
            /* process.on/once/off/removeListener/... — the measured
             * signal-registration surface. Signals are never delivered;
             * the handlers simply never fire (documented deviation). */
            static const char* kProcEmitterFNs[] = {
                "on", "addListener", "once", "off", "removeListener",
                "removeAllListeners", "setMaxListeners", "listenerCount",
            };
            uint32_t nm = 0;
            const MNativeEntry* ee = m_registry_table(MREG_EVENTS_METHODS, &nm);
            for (size_t k = 0; k < sizeof kProcEmitterFNs / sizeof kProcEmitterFNs[0]; k++)
                for (uint32_t j = 0; j < nm; j++)
                    if (strcmp(ee[j].name, kProcEmitterFNs[k]) == 0) {
                        MFn* fn = m_native_fn_at_impl(vm,
                                    m_registry_offset(MREG_EVENTS_METHODS, j));
                        m_native_fn_set_name(fn, ee[j].name);
                        m_object_set(m_as_obj(vm->globals[i]),
                                     m_ptr_value(m_string_new(ee[j].name,
                                                  (uint32_t)strlen(ee[j].name))),
                                     m_fn_value(fn));
                    }
        }
    /* performance — timeOrigin (epoch ms) planted; the host monotonic
     * boot constant seeds now()'s floor (m_host_perf_boot) */
    {
        int gi = host_global_index("performance");
        if (gi >= 0 && m_is_obj(vm->globals[gi])) {
            struct timespec rt, mn;
            clock_gettime(CLOCK_REALTIME, &rt);
            clock_gettime(CLOCK_MONOTONIC, &mn);
            double origin = (double)rt.tv_sec * 1000.0 + (double)rt.tv_nsec / 1e6;
            double mono = (double)mn.tv_sec * 1000.0 + (double)mn.tv_nsec / 1e6;
            m_host_perf_boot(mono);
            m_object_set(m_as_obj(vm->globals[gi]),
                         m_ptr_value(m_string_new("timeOrigin", 10)),
                         m_number_value(origin));
        }
    }
    /* Symbol.asyncIterator is a plain string in the Mikro profile — the
     * well-known symbol protocol doesn't exist yet (documented
     * deviation); class computed-key methods need *a* stable string key */
    {
        for (uint32_t i = 0; i < nGlobals; i++)
            if (strcmp(g[i].name, "Symbol") == 0 && m_is_obj(vm->globals[i])) {
                MString* key = m_string_new("asyncIterator", 13);
                m_object_set(m_as_obj(vm->globals[i]), m_ptr_value(key),
                             m_ptr_value(m_string_new("Symbol(asyncIterator)", 21)));
            }
    }
    /* — the native function face law — every resident carries
     * own `name` and (where node carries one) own `length` as spec own
     * data props: {writable:false, enumerable:false, configurable:true}
     * — hasOwnProperty/propertyIsEnumerable/for-in/gOPD/delete all answer
     * node-true through the generic object paths, and the strict-write
     * TypeError follows from non-writability. Mint all residents first
     * (the mint is allocation + a table lookup, never behavior), then
     * plant. Symbol-keyed residents (@@name) take the spec's
     * "[Symbol.x]" own-name; mikro's internal identity names stay
     * untouched. -1 = internal/host residents with no node twin in
     * slice: no length plant (nothing claimed that isn't measured). */
    {
        for (uint32_t i = 0; i < sNativeCount; i++) {
            MFn* f = m_native_fn_at_impl(vm, i); /* mint all residents */
            FnProp* p = m_fnprops_attach(vm, f);
            if (!p->props) p->props = m_object_new();
            const char* res = f->name ? f->name : "";
            char buf[64];
            const char* nm = res;
            if (res[0] == '@' && res[1] == '@') {
                /* @@match -> [Symbol.match] (spec own-name) */
                snprintf(buf, sizeof buf, "[Symbol.%s]", res + 2);
                nm = buf;
            }
            MString* pname = m_string_new(nm, (uint32_t)strlen(nm));
            MValue nameKey = m_ptr_value(m_string_ascii("name"));
            if (!m_object_find(p->props, nameKey)) {
                m_object_set(p->props, nameKey, m_ptr_value(pname));
                m_object_set_attrs(p->props, nameKey, MP_CONFIGURABLE);
            }
            int len = kNativeLength[i];
            if (len >= 0) {
                MValue lkey = m_ptr_value(m_string_new("length", 6));
                if (!m_object_find(p->props, lkey)) {
                    m_object_set(p->props, lkey, m_number_value((double)len));
                    m_object_set_attrs(p->props, lkey, MP_CONFIGURABLE);
                }
            }
        }
    }
    /* node's own-key order on the two intrinsic faces (Promise
     * property-order / executor-function-property-order) — mikro's
     * resident faces mint by append, node plants
     * length,name,prototype first, then the statics in its own order.
     * Rebuild the two props objects in node's exact insertion order. */
    /* the intrinsic-order post-pass (introduced for Promise):
     * rebuild a resident intrinsic ctor's own props in node's insertion
     * order — node mints length,name,prototype first, then its statics;
     * mikro's resident faces mint by append. Stragglers keep their
     * relative tail order */
    {
        static const char* const kPromiseOrder[] = {
        "length", "name", "prototype",
        "all", "allSettled", "any", "race", "resolve", "reject",
        "withResolvers", "try",
    };
    static const char* const kObjectOrder[] = {
        "length", "name", "prototype",
        "assign", "getOwnPropertyDescriptor", "getOwnPropertyDescriptors",
        "getOwnPropertyNames", "getOwnPropertySymbols", "hasOwn",
        "is", "preventExtensions", "seal", "create", "defineProperties",
        "defineProperty", "freeze", "getPrototypeOf", "setPrototypeOf",
        "isExtensible", "isFrozen", "isSealed", "keys", "entries",
        "fromEntries", "values", "groupBy",
    };
    static const char* const* kOrders[] = { kPromiseOrder, kObjectOrder };
    static const char* const kOrderNames[] = { "Promise", "Object" };
    for (uint32_t oi = 0; oi < 2; oi++) {
        int gi = host_global_index(kOrderNames[oi]);
        if (gi < 0 || !m_is_fn(vm->globals[gi])) continue;
        MFn* fn = m_as_fn(vm->globals[gi]);
        FnProp* p = fnprops_find(fn);
        if (!p || !p->props) continue;
        const char* const* order = kOrders[oi];
        uint32_t on = oi == 0 ? 11 : 26;
        MObject* old = p->props;
        MObject* fresh = m_object_new();
        for (uint32_t k = 0; k < on; k++) {
            MValue key = m_ptr_value(m_string_ascii(order[k]));
            MValue* vp = m_object_find(old, key);
            if (!vp) continue;
            int isAcc = 0;
            uint8_t at = m_object_own_attrs(old, key, &isAcc);
            m_object_set(fresh, key, *vp);
            m_object_set_attrs(fresh, key, at);
        }
        /* any stragglers keep their relative tail order */
        for (uint32_t i = 0; i < old->count; i++) {
            MValue key = old->props[i].key;
            if (m_object_find(fresh, key)) continue;
            int isAcc = 0;
            uint8_t at = m_object_own_attrs(old, key, &isAcc);
            m_object_set(fresh, key, old->props[i].val);
            m_object_set_attrs(fresh, key, at);
        }
        p->props = fresh;
    }

        /* the NewPromiseCapability executor (internal arm 9) — node
         * mints it as an anonymous built-in fn: own length=2, name="",
         * both {c:true}; mikro's internal identity must not leak */
        {
            MFn* arm9 = m_native_fn_at_impl(vm,
                m_registry_offset(MREG_PROMISE_INTERNAL, 9));
            FnProp* a9 = m_fnprops_attach(vm, arm9);
            MObject* fresh = m_object_new();
            MValue lkey = m_ptr_value(m_string_ascii("length"));
            m_object_set(fresh, lkey, m_number_value(2));
            m_object_set_attrs(fresh, lkey, MP_CONFIGURABLE);
            MValue nkey = m_ptr_value(m_string_ascii("name"));
            m_object_set(fresh, nkey, m_ptr_value(m_string_ascii("")));
            m_object_set_attrs(fresh, nkey, MP_CONFIGURABLE);
            a9->props = fresh;
        }
        /* — the species accessor: node mints a getter-only accessor
         * named "get [Symbol.species]" returning `this` verbatim
         * (any this, undefined included), {e:false, c:true}, as the
         * last own key of Array, Map, Set, Promise, RegExp,
         * ArrayBuffer — and on the abstract %TypedArray% intrinsic,
         * which the kind ctors (Int8Array…) inherit through the
         * fnProto link (node: Int8Array[Symbol.species] resolves at
         * chain level 1). All seven mint here in node's own-key
         * position (last). */
        {
            /* table order == plant order: Promise 0, Array 1, Map 2,
             * Set 3, RegExp 4, ArrayBuffer 5 */
            static const char* kSpeciesOwn[] = {
                "Promise", "Array", "Map", "Set", "RegExp", "ArrayBuffer",
            };
            for (int si = 0; si < 6; si++) {
                int gi = host_global_index(kSpeciesOwn[si]);
                if (gi < 0 || !m_is_fn(vm->globals[gi])) continue;
                MFn* fn = m_as_fn(vm->globals[gi]);
                FnProp* p = fnprops_find(fn);
                if (!p) p = m_fnprops_attach(vm, fn);
                MValue sk = sym_boot_symbol(vm, "species");
                if (p && sk != M_UNDEFINED) {
                    if (!p->props) p->props = m_object_new();
                    MFn* gfn = m_native_fn_at_impl(vm,
                        sSegOff[MREG_PROMISE_SPECIES] + (uint32_t)si);
                    gfn->name = "get [Symbol.species]";
                    m_object_set_accessor_attrs(p->props, sk,
                                                m_fn_value(gfn),
                                                M_UNDEFINED,
                                                MP_CONFIGURABLE);
                }
            }
            /* the abstract %TypedArray% intrinsic — the kind ctors'
             * fnProto chain resolves it at level 1 (node's own-key
             * position: after the from/of statics) */
            if (sTaIntrinsic) {
                FnProp* p = fnprops_find(sTaIntrinsic);
                MValue sk = sym_boot_symbol(vm, "species");
                if (p && p->props && sk != M_UNDEFINED) {
                    MFn* gfn = m_native_fn_at_impl(vm,
                        sSegOff[MREG_PROMISE_SPECIES] + 6);
                    gfn->name = "get [Symbol.species]";
                    m_object_set_accessor_attrs(p->props, sk,
                                                m_fn_value(gfn),
                                                M_UNDEFINED,
                                                MP_CONFIGURABLE);
                }
            }
        }
    }
    vm->nGlobals = nGlobals;
    /* node:* builtin module namespaces (the slice's entire "module
     * system"); the loop's io handler is wired by main.c — the
     * composition root owns the io handoff */
    m_module_namespaces_init(vm);
}
