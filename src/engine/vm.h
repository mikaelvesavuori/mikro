#ifndef MIKRO_VM_H
#define MIKRO_VM_H

#include <stdbool.h>
#include "value.h" /* MValue — FnProp carries the extends clause value */

/* function-valued classes: prototypes + statics attached to function
 * values (see vm.c). Defined here so natives in object.c can reach it. */
typedef struct {
    struct MFn* fn;
    struct MObject* proto;
    struct MObject* props;
    MValue superClass; /* the `extends` clause value; M_UNDEFINED for base
                          classes, M_NULL for `extends null`               */
    MValue fnProto;    /* the function's [[Prototype]] link — set for the
                          typed-array kind ctors (-> %TypedArray%) and M_NULL
                          on the intrinsic itself (mikro ships no
                          Function.prototype). M_UNDEFINED (the default from
                          attach) = fall back to p->proto, the flat-model law */
    MValue dynParent;  /* the runtime [[Prototype]] of the function, set by
                          Object.setPrototypeOf: consulted before superClass
                          by super() (spec GetSuperConstructor is
                          [[GetPrototypeOf]] at call time); M_UNDEFINED
                          for never-reparented functions                    */
    /* private instance method/accessor closures, one per member per class,
     * minted at class creation (module frame — the enclosing scope's cells
     * capture correctly there). The ctor prelude installs them onto each
     * instance from here: spec identity (one function object per class)
     * and the frame each closure captures match the declaration scope. */
    uint32_t privCount;
    MValue privClosures[64];
    uint32_t privIds[64];
} FnProp;
FnProp* fnprops_find(struct MFn* f);

/* function integrity levels (functions are ordinary objects
 * for seal/freeze). A side table, not FnProp — creating a class-props
 * record would hide the plain `F.prototype = x` registry. */
uint8_t m_fn_integrity(struct MFn* f);
void m_fn_set_integrity(struct MFn* f, uint8_t level);

#include "common.h"
#include "compile.h"
#include "value.h"

/* absorb boundary sentinel (see vm.c): OP_RETURN with retPc == this returns
 * at the absorb exit with absorbTag set — used for promise reaction calls
 * so a handler's exception becomes a rejection, never an escape */
#define ABSORB_BOUNDARY 0xfffffffeu

typedef struct VM VM;

/* The promise/async machinery crosses the vm.c boundary; natives in
 * object.c reach the pieces they need through these accessors instead of
 * the VM's private layout. */
struct MReaction;
#include "host.h"

MValue m_call_absorbing(VM* vm, MValue handler, MValue arg, int* threw);
MValue m_call_absorbing_this0(VM* vm, MValue handler, MValue thisv,
                              int* threw);
MValue m_call_absorbing_this2(VM* vm, MValue handler, MValue thisv,
                               MValue a, MValue b, int* threw);
MValue m_call_absorbing_this1(VM* vm, MValue handler, MValue thisv,
                              MValue a, int* threw);
MValue m_call_absorbing_va(VM* vm, MValue handler, MValue* argv,
                            uint32_t argc, int* threw);
/* the promise-capability tier: IsConstructor + [[Construct]] for natives */
bool m_is_constructor(VM* vm, MValue v);
MValue m_construct_absorbing(VM* vm, MValue callee, MValue* argv,
                             uint32_t argc, int* threw);
MValue m_vm_get_prop(struct VM* vm, MValue obj, const char* name);
void m_vm_set_prop(struct VM* vm, MValue obj, const char* name, MValue val);
MValue m_vm_get_prop_spec(struct VM* vm, MValue obj, const char* name);
MValue m_vm_get_prop_key(struct VM* vm, MValue obj, MValue key);
void m_vm_set_prop_key(struct VM* vm, MValue obj, MValue key, MValue val);
MValue m_vm_delete_prop_quiet(MValue obj, MValue key);
/* the spec OrdinaryToPrimitive protocol — exceptions propagate raw
 * through the exec unwind; objects fold to primitives with full
 * @@toPrimitive / toString / valueOf fidelity (impl-ToPrimitive) */
MValue m_vm_to_primitive(VM* vm, MValue v, uint8_t hint);
MValue m_key_to_string(VM* vm, MValue key); /* spec 7.1.14 ToPropertyKey (rows shared with object.c) */
int prim_spec_object(MValue v); /* spec IsObject-shaped tag gate (shared with object.c) */
MValue ordinary_to_primitive(VM* vm, MValue v, int isStr); /* spec 7.1.1.1 folder (the Date face's core) */
MObject* m_iter_proto_by_offset(uint32_t nextOffset);
/* the throwing ToString fold — hint 2; exceptions propagate raw */
MValue m_vm_to_string(VM* vm, MValue v);/* a global's materialized value (see init_runtime); M_UNDEFINED out of range */
MValue m_regexp_face_brand_key(void); /* the [[RegExpMatcher]] hidden key  */
MValue m_regexp_face_word_key(void); /* the hidden flags word  */
MValue m_regexp_face_source_key(void); /* the hidden source slot  */
int m_fn_is_intrinsic_regexp_exec(struct MFn* f);
/* is this MFn a native resident (not a bound trampoline)? */
int m_fn_is_native_resident(struct MFn* f);
MValue m_vm_global_at(VM* vm, int globalIndex);
int m_vm_native_construct(VM* vm); /* 1 while a native ctor runs under [[Construct]]  */
struct MObject* m_vm_kind_proto(VM* vm, const char* globalName); /* the kind prototype methods object  */
const char* m_vm_genfn_tag(VM* vm, MValue v); /*  the generator-function face tag, null for plain functions */
MValue m_call_absorbing2(VM* vm, MValue handler, MValue a, MValue b,
                         int* threw);
MFn* m_native_fn_at(VM* vm, uint32_t idx);
/* the typed-array tier: decode which concrete ctor fn a value is (or -1).
 * vm.c owns sSegOff and the private MFn layout. */
int m_typedarray_kind_of(VM* vm, MValue thisv);
MValue m_fn_bind(VM* vm, MValue thisv, MValue* args, uint32_t argc);
/* — the family constructor natives call this with
 * 0=%GeneratorFunction%, 1=%AsyncGeneratorFunction%, 2=%AsyncFunction%
 * when invoked with zero arguments (the zero-argument
 * CreateDynamicFunction case; any argument keeps the eval-family
 * refusal). Mints a fresh empty-body closure. */
MValue m_family_mint(VM* vm, int family);
/* Function.prototype.toString — the real law (see object.c/vm.c;
 * host.c registers it as its own registry segment) */
MValue native_fn_toString(struct VM* vm, MValue thisv, MValue* args,
                          uint32_t argc);
const MNativeEntry* m_registry_table(MRegId id, uint32_t* count);
FnProp* m_fnprops_attach(struct VM* vm, struct MFn* f);
MValue m_fn_own_property_names(struct VM* vm, MValue fnValue);
int m_fn_has_own_key(struct VM* vm, MValue fnValue, MValue key);
MValue m_fn_own_descriptor(struct VM* vm, MValue fnValue, MValue key);
void m_native_fn_set_name(MFn* fn, const char* name);
uint32_t m_registry_offset(int regId, uint32_t i);
/* the shared iterator drive : the boot @@iterator
 * symbol, the throwing collect (for-of's exact texts), and the
 * iterable probe Array.from's fork turns on */
MValue iter_boot_symbol(VM* vm);
MValue sym_boot_symbol(VM* vm, const char* name);
/* the adoption-site sec-promise-resolve : Get(v, "constructor")
 * under absorb; SameValue(C, %Promise%) → v rides; else
 * NewPromiseCapability(%Promise%) + Call(resolve, v) — returns the promise
 * to suspend on. Throws via the exec unwind on a poisoned getter/ctor */
MValue m_promise_resolve_value(VM* vm, MValue v);
MValue m_promise_resolve_value_capture(VM* vm, MValue v, int* isAbrupt);
/* the for-await sync carriage: %AsyncFromSyncIteratorPrototype%.next()
 * for the boot's $sync path — mints the wrap promise synchronously
 * (sync IteratorNext + the continuation's PromiseResolve law); the
 * enclosing OP_AWAIT suspends on it (the Await(nextResult) hop) */
MValue m_afor_wrap(VM* vm, MValue iterV);
void iter_collect(VM* vm, MValue coll, MArray* dst);
int iter_is_iterable(VM* vm, MValue coll);
/* the next()/{value,done} tail of iter_collect — for callers that
 * already hold the iterator object (the ES2025 Set-like record's
 * keys() invocation) */
void iter_drain(VM* vm, MValue it, MArray* dst);
/* the spec IteratorClose tier (close path): GetMethod +
 * Call with the pending completion deciding who wins. Export for the
 * iterator-helpers tier : normal-completion closes propagate
 * close failures; throw-completion closes swallow them. Returns
 * M_ITER_DONE when there is nothing to settle (no return / swallowed);
 * otherwise the inner result object (Object-ness is the caller's —
 * spec IteratorClose step "innerResult.[[Value]] is not an Object →
 * throw a TypeError"). */
MValue m_iterator_close(VM* vm, MValue iterV, int isThrow);
MValue m_iterator_close_absorbing(VM* vm, MValue iterV, int* threw);
/* a property Get whose exception is captured instead of escaping —
 * the read twin of m_call_absorbing_va (the Iterator helpers tier:
 * IteratorNext's done/value Gets on a user-supplied next() result
 * are user code and must see the close-on-abrupt laws) */
MValue m_get_absorbing(VM* vm, MValue obj, MValue key, int* abrupt);
/* the ToNumber twin (the take/drop limit goes through
 * IfAbruptCloseIterator on coercion failure) */
MValue m_to_number_absorbing(VM* vm, MValue v, int* abrupt);
/* the toPrimitive twin — a Symbol-hint coercion (or an object whose
 * toString throws) must close the source iterator in the taking
 * faces, not escape raw. Same ABSORB_BOUNDARY shape. */
MValue m_to_primitive_absorbing(VM* vm, MValue v, uint8_t hint, int* abrupt);
MObject* m_iter_base_proto(void);     /* %IteratorPrototype%  */
MObject* m_regexp_string_iter_proto(void); /* %RegExpStringIteratorPrototype%  */
MObject* m_iter_helper_proto(void);   /* %IteratorHelperPrototype% */
MObject* m_wrap_iter_proto(void);     /* %WrapForValidIteratorPrototype% */
MValue get_prop_key(VM* vm, MValue obj, MValue key);
void m_array_named_set(struct VM* vm, MArray* a, MValue key,
                       MValue receiver, MValue val, uint8_t forceAttrs);
MObject* m_array_named_store(struct VM* vm, MArray* a, int create);
void set_index(VM* vm, MValue obj, MValue key, MValue val);
/* a chain walk: strings through the string-key getter, symbols through
 * symbol_get */
struct MObject* m_date_proto(VM* vm); /* the Date.prototype methods object  */

struct MReaction* m_vm_current_reaction(VM* vm);
void m_vm_set_current_reaction(VM* vm, struct MReaction* r);

/* async frame suspension : a suspended body's record is owned by
 * the awaited promise's reaction; vm.c captures/resumes/marks it. */
struct MSuspend;
void m_suspend_mark(struct MSuspend* s);
void m_suspend_resume(struct VM* vm, struct MSuspend* s, uint8_t state,
                      MValue value);
/* an await reaction fired; the vm clears its parked-entry root if it was
 * this one */
void m_vm_note_reaction_fired(struct VM* vm, struct MReaction* r);

/* — generators —
 * One GC-held node per generator instance (GC_GEN in gc.h; the node's
 * tracer marks the whole suspended window through m_suspend_mark). The
 * JS-visible value is a plain face object (hidden \x01 slot 'gn' carries
 * m_ptr_value(node), the iterator-objects pattern) whose
 * next/return/throw/@@iterator are MREG_GEN_METHODS natives. The body
 * only ever runs through the driver: it builds or resumes the frames
 * at the node's floor boundary, and OP_YIELD/OP_YIELD_STAR hand control
 * back through the same C boundary OP_AWAIT established. */
struct MGenerator;
enum {
    M_GEN_FRESH = 0,   /* g() called, never next()'d: the body never ran */
    M_GEN_YIELD = 1,   /* parked at OP_YIELD: sus holds the frames       */
    M_GEN_DELEG = 2,   /* parked at OP_YIELD_STAR: delegate drives       */
    M_GEN_DONE  = 3,   /* the body returned (or a return() completed)    */
    M_GEN_AWAITING = 4, /* async only: an OP_AWAIT parks the frames on a
                         * promise reaction; the continuation re-drives */
};
/* the drive kinds the natives request */
enum {
    M_GEN_NEXT = 0,    /* next(v): inject v (fresh ignores it)          */
    M_GEN_RET  = 1,    /* return(v): the return-completion              */
    M_GEN_THROW = 2,   /* throw(e): the throw-completion                 */
};
/* mint node + face and install the shared-prototype methods; the args
 * array (or M_UNDEFINED) rides for the first next()'s prologue */
MValue m_gen_new(struct VM* vm, MValue fnv, MValue thisv, MValue args,
                  int isAsync);
/* the node behind a face, or null for non-generators */
struct MGenerator* m_gen_node_of(MValue face);
/* the flavor: 1 for an AsyncGenerator's node (the a-natives guard) */
int m_gen_is_async(struct MGenerator* g);
/* {value, done} for every drive; throw-completions the driver cannot
 * place escape as exceptions from the native (node law: .throw on a
 * done generator rethrows at the caller) */
MValue m_gen_result(MValue value, int done);
/* spec CreateListFromArrayLike(items) — the argument list
 * Function.prototype.apply builds out of an array-like receiver
 * (objects only; the caller gates primitives with TypeError) */
struct MArray;
MArray* m_create_list_from_array_like(struct VM* vm, MValue items);
int spec_is_object(MValue v);
/* the [[Get]] hop walker for canonical indices — MArray hops
 * (idxAttrs accessors fire with the original receiver), MObject hops
 * (own accessors fire / own slots), MFn hops; *out set + 1 returned
 * when present. The per-instance override (setPrototypeOf) rides
 * m_next_proto_value, so both kinds of [[Prototype]] are crossed */
int m_proto_chain_index_get(struct VM* vm, MValue receiver, uint32_t i,
                             MValue* out);

/* OrdinaryHasProperty for a string key, accessors not fired — the
 * InstallErrorCause presence check (spec ES2022) */
int value_has_string_prop(VM* vm, MValue obj, MValue key);
/* the named store — lazily-minted, kind-proto-chained own-prop storage for exotic receivers (arrays, promise faces) */
MObject* carrier_store(struct VM* vm, MValue recv, int create);
uint8_t carrier_no_extend(MValue recv); /* the carrier kinds' integrity bit (arr/promise/views) — 1 = non-extensible */
void m_carrier_named_set(struct VM* vm, MValue self, MValue key, MValue receiver, MValue val, uint8_t forceAttrs);
/* full drive: builds/resumes the body per the state machine above and
 * returns a boxed {value, done} (or throws, per the law tables) */
MValue m_gen_drive(struct VM* vm, struct MGenerator* g, int kind, MValue v);
/* the async drive : queues the request and returns the
 * fresh promise the caller reads; the body's arms settle it later */
MValue m_gen_adrive(struct VM* vm, struct MGenerator* g, int kind, MValue v);
/* the interpreter's yield handshake unwinds here are vm.c-private; the
 * natives reach them only through m_gen_drive */


/* Runs a compiled program on the stack VM. Returns a process exit code. */
int vm_run(Program* prog);

/* Raise an exception: find the innermost active handler (if any) and resume
 * its frame at the catch pc, with `v` as the exception value. If no handler
 * is active anywhere in the live frames, prints the uncaught value and
 * exits the process (spec propagation to the host). Does not return. */
_Noreturn void m_throw(VM* vm, MValue v);

MValue m_next_proto_value(struct VM* vm, MValue v);
MObject* kind_proto_singleton(struct VM* vm, MValue v); /* the flat-carrier chain opener */
/* Build the standard error object for a thrown runtime error and throw it.
 * fmt+args produce the message; `name` is the spec constructor name
 * ("TypeError", "RangeError", …). The object links to the Error prototype
 * table, so `x instanceof Error` is true. */
_Noreturn void m_throw_named(VM* vm, const char* name, const char* fmt, ...);

/* Construct the error object without throwing (plain-call Error("msg")
 * uses this shape internally too). */
MValue m_error_value(VM* vm, const char* name, const char* message);

#endif
MObject* chain_hop_named(VM* vm, MValue cur);
