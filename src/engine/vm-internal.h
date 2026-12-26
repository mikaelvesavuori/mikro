/* vm-internal.h — the implementation surface shared between the vm
 * strata: vm.c (the interpreter core), vm-async.c (the suspension/
 * generator/async-drive machinery), vm-props.c (the property tier)
 * and vm-boot.c (the registry/boot lane). Engine-internal
 * only: never installed, never included by the runtime/io/crypto
 * tiers. vm.h stays the public engine interface (the M_GEN_* enum and
 * the exported generator/suspension prototypes live there); this header
 * carries the definitions both engine translation units need. */
#ifndef MIKRO_VM_INTERNAL_H
#define MIKRO_VM_INTERNAL_H
#include <setjmp.h>
#include "vm.h"
#include "host.h" /* MREG_COUNT — sSegOff's lane is shared */

/* retPc sentinels + capacities shared by both translation units */
#define CALL_BOUNDARY 0xFFFFFFFFu /* OP_RETURN returns to a nested m_call_value */
#define YIELD_BOUNDARY 0xfffffffcu /* a generator body's floor frame — OP_YIELD's
                                      handoff and the body's plain OP_RETURN both
                                      unwind there  */
#define FRAMES_MAX 200
#define HANDLERS_MAX 512

typedef struct MThisCell MThisCell;   /* full definition in vm.c */
typedef struct BrandNode BrandNode;    /* full definition in vm.c */
typedef struct MUpvalue MUpvalue;      /* full definition in the VM block below */

/* the plain-function .prototype side table's record (defined here so
 * the mint path in vm-async.c can reach the lookup; the table itself
 * stays static in vm.c) */
typedef struct {
    MFn* fn;
    MValue value;   /* explicit write wins over the lazy default */
    MValue defObj;  /* the lazily-created default, once created */
    uint32_t assigned; /* spec: an explicit f.prototype write — even one
                          of a non-object — makes Get return the recorded
                          value (the generator mint falls back to the
                          realm intrinsic then) */
} PlainProto;

/* the handler/checkpoint bookkeeping both translation units rebuild
 * on capture/resume (defined in vm.c — engine-internal) */
typedef struct MHandler {
    uint32_t frameIdx; /* frames[frameIdx] is the handler's frame     */
    uint32_t sp;       /* stack height at OP_PUSH_HANDLER              */
    uint32_t pc;       /* handler's first instruction                  */
} MHandler;
extern MHandler sHandlers[HANDLERS_MAX];
extern uint32_t nHandlers; /* LIFO stack top */

typedef struct MCheckpoint {
    jmp_buf jb;
    struct MCheckpoint* next;
    uint32_t frameFloor; /* this exec owns frames[floor, ∞): the outermost
                            exec owns everything (floor 0); an m_call_value
                            boundary exec owns its boundary frame onward     */
} MCheckpoint;

/* the unwind pair is mask-free, on purpose. Plain setjmp saves and
 * restores the signal mask — one sigprocmask(2) per checkpoint arm on
 * macOS/glibc — and the call protocol arms a checkpoint on every
 * absorbing boundary, so the syscall lands on every native call and
 * dominated the hot profiles (get-200-hit spent ~31% of its samples in
 * sigprocmask/sigaltstack). Nothing in the runtime installs signal
 * handlers or touches the mask between the arm and the unwind, so the
 * saved mask is always the restored mask: pure cost, no semantics.
 * The pair must stay matched: _setjmp unwinds through _longjmp.
 *   - Apple: _setjmp/_longjmp are declared unconditionally in
 *     <setjmp.h>; use them.
 *   - glibc: _setjmp is unconditionally declared, but _longjmp hides
 *     behind __USE_MISC/__USE_XOPEN — invisible under `-std=c11`
 *     (strict ISO), where clang rejects the implicit declaration
 *     (-Werror). No behavior is lost by the fallback: glibc's own
     * header `#define`s setjmp(env) to _setjmp(env) (mask-free save)
     * and longjmp restores the mask only if the save captured one —
     * so the plain pair IS the mask-free pair on glibc.
 *   - musl (everywhere else): setjmp is mask-free already, so the
 *     macro is a plain pass-through there. */
#if defined(__APPLE__)
#define m_setjmp(env) _setjmp(env)
#define m_longjmp(env, val) _longjmp(env, val)
#else
#define m_setjmp setjmp
#define m_longjmp longjmp
#endif

typedef struct {
    int isConstruct; /* frames entered by OP_NEW: non-object returns yield
                       the fresh instance instead (spec) */
    uint8_t isSuperCall; /* frames entered by OP_SUPER_CALL: the parent
                       constructor's result binds to the derived frame's
                       `this`, and super() itself evaluates to undefined */
    uint32_t retPc;
    Program* retUnit;
    uint32_t retBase;
    MFn* retFn;
    MValue retThis;
    uint32_t retSp; /* stack index of the callee value */
    uint32_t handlerEntry; /* nHandlers at frame entry: the frame's own
                              handlers occupy [handlerEntry, nHandlers) */
    MValue asyncPromise; /* async function frames: promise to settle on
                            return/unwind (M_UNDEFINED otherwise) */
    uint32_t localsBase; /* stack index of this frame's first local slot */
    MThisCell* thisCell; /* derived-ctor construct frames: this invocation's
                           * shared this-binding home (lexical arrows read
                           * and rebind it — spec's env-record sharing);
                           * null on every other shape */
    uint8_t superRebind; /* super-called frames whose derived side was
                          * already bound: the parent ran (spec order);
                          * the pop path throws the double-bind
                          * ReferenceError instead of binding */
    uint8_t isEntry;   /* the one program frame (vm_run's): top-level
                        * await may suspend it */
    uint32_t argCount;  /* the actual argc this frame was called with —
                          * the implicit derived ctor forwards exactly
                          * these through OP_SUPER_CALL_FORWARD (the
                          * 64-slot envelope pads missing args, which
                          * must not count as supplied) */
    MValue genNode;  /* generator frames : m_ptr_value(MGenerator)
                       * while this frame belongs to a generator's drive —
                       * OP_YIELD finds its node here; M_UNDEFINED else */
    uint32_t genFloor; /* the drive's floor frame index: the capture and
                       * boundary unwind both operate [genFloor, fcount) */
    uint32_t paramBound; /* parameters bound so far in textual order —
                       * the parameter-TDZ bookkeeping (OP_PARAM_BIND) */
    uint8_t retThrough; /* frames whose OP_RETURN carries a pending
                          * return-completion straight through to the
                          * generator boundary (a finally wrapper at a
                          * .return()'d suspended yield) */
    MFn* newTarget; /* construct frames: the new.target this invocation
                     * threads through a derived chain (OP_NEW seeds it
                     * with the callee; super() inherits it) — the
                     * instance's prototype comes from it, spec
                     * OrdinaryCreateFromConstructor once per chain */
    /* tier (deviations §32): the private-name brand minted by the
     * class evaluation currently running in this frame (OP_MINT_BRAND
     * / OP_END_BRAND); closures minted while it is set bind it as
     * their [[PrivateBrand]] chain node. Raw C pointer — BrandNode is
     * heap-allocated, immutable after mint, never freed (bounded by
     * private elements per class evaluation) */
    BrandNode* pendingBrand;
} Frame;

/* — async frame suspension —
 *
 * An async body awaiting a promise only a later tick can settle saves
 * its frame here and returns the promise to its caller (the same data
 * operation an async return performs); the record is attached to the
 * awaited promise as a reaction and re-enters the interpreter when
 * that promise settles. Frames are data in this engine (vm->frames),
 * so this is save/restore, never a C-stack unwind.
 *
 * Slots are the operand window [localsBase, sp) verbatim — locals and
 * live temporaries. Handlers and upvalue-cell offsets are stored
 * relative so they rebase onto the fresh stack location at resume.
 * Closed cells are marked as roots while the record is alive: a cell
 * whose only remaining holder is this continuation is still its
 * binding. */
typedef struct MSuspend {
    Frame frame;          /* the suspended frame, verbatim */
    MValue* slots;        /* operand window [localsBase, sp) */
    uint32_t nslots;
    MHandler* handlers;   /* the body's own handler entries, rebased */
    uint32_t nhandlers;
    uint32_t* upOff;      /* cell -> slot offset within the window */
    MUpvalue** upCell;
    uint32_t nup;
    Program* unit;        /* the body's own registers at suspension */
    MFn* fn;
    MValue thisVal;
    MThisCell* thisCell;
    uint32_t resumePc;    /* first instruction after the OP_AWAIT */
    /* — (generators) — a capture may span many frames: a yield
     * fires inside a finally wrapper above the generator's floor, so
     * the whole chain [floor, fcount) is saved verbatim and rebased on
     * resume. The async path leaves frames null / nframes 0 and its
     * single frame rides s->frame as before. */
    Frame* frames;        /* frame[floor..top) verbatim, rebased to winBase  */
    uint32_t nframes;
    uint32_t winBase;     /* the floor frame's localsBase at capture         */
    uint32_t handlerBase;/* the floor frame's handlerEntry at capture       */
    uint32_t thunkPc;    /* OP_YIELD/OP_YIELD_STAR's return-completion pc   */
    uint8_t fresh;     /* the capture is the never-started parameter prologue
                          (the call-time ghost) — return()/throw() on a fresh
                          generator must not enter the body                */
    uint8_t swallow;   /*  the awaited promise's rejection is
                          swallowed to the M_ITER_DONE sentinel instead of
                          delivered to handlers — the async IteratorClose
                          on a throw completion keeps the pending
                          completion no matter what the return()
                          promise does (spec: AsyncIteratorClose 5-6) */
    uint8_t yieldDrain; /*  this park is an async generator's
                          yield (Yield(arg) = AsyncGeneratorYield(Await(arg))):
                          on the operand-await's fulfillment the resumption
                          settles the head request with the awaited value
                          (spec CompleteStep) and a queued request continues
                          the body synchronously with its completion
                          (spec UnwrapYieldResumption) — else the frames
                          re-park as suspended-yield (M_GEN_YIELD)          */
} MSuspend;

typedef struct MGenerator MGenerator;

struct MGenerator {
    GcNode gc;
    MValue fn;        /* the generator closure */
    MValue thisVal;   /* the receiver captured at the g() call */
    MValue args;      /* MArray of call-time args (or M_UNDEFINED) */
    struct MSuspend* sus; /* the parked frames while yield/deleg */
    MValue delegate;  /* deleg: the delegate iterator (yield*) */
    MValue delegateNext; /* deleg: the delegate's next method, read once
                          * per delegation (node's law, probed: three
                          * pulls read the getter exactly once) and
                          * cached for the remaining drives */
    MValue passThrough; /* deleg: the delegate's own result object —
                         * the intermediate handout is that object
                         * (node's identity law), never a fresh mint */
    uint8_t state;    /* M_GEN_* (vm.h) */
    uint8_t done;
    /* — the async flavor : a FIFO of next/return/throw
     * requests waiting for the body. Each is a flat [promise, kind, arg]
     * triple inside one MArray; the head settles when the body YIELDs
     * or RETURNs, and a queued request immediately re-drives the same
     * exec (the FIFO law). curReq mirrors the head the
     * current drive carries; the body frame's asyncPromise holds the
     * same promise so the m_throw async-rejection conversion rejects
     * exactly the observable request (the free law). */
    MValue reqs;      /* MArray of pending [p, kind, v] triples */
    MValue curReq;    /* the in-flight request's promise */
    uint8_t driving;  /* a drive loop owns the node (or an await parks
                         it mid-drive: the reaction continues the drive) */
    uint8_t isAsync;  /* the asyncgen flavor */
    uint16_t pad;
};

/* capacities shared by both translation units */
#define STACK_MAX 16384

/* the VM's open-cell list — implementation type; vm-async.c's capture
 * and resume walk it directly */
typedef struct MUpvalue MUpvalue;
struct MUpvalue {
    GcNode gc;
    struct MUpvalue* next;
    int open;
    uint32_t abs; /* absolute stack index while open */
    MValue val;   /* storage once closed */
};

/* the MFn closure/native representation — implementation type;
 * vm-async.c's capture tables index fn->idx / walk fn->nUp directly */
struct MFn {
    GcNode gc;    /* closures + bound trampolines are collector nodes;
                   * natives never are — idx carries MFN_NATIVE and the
                   * GC skips them in m_gc_mark_fn_payload */
    const char* name;
    uint32_t idx;  /* root Program function table index, or MFN_NATIVE|n */
    uint32_t nUp;  /* == def->nUp at creation; up[] is sized by it */
    MValue thisv;  /* arrows: the this captured at closure-creation time */
    struct MThisCell* lexThis; /* arrows created inside a derived ctor: the
                                * invocation's shared this-binding home —
                                * `this` reads and super() both resolve
                                * through it (the spec's captured function
                                * environment), not the stale thisv copy */
    /* bound-fn state (Function.prototype.bind): non-null target marks a
     * trampoline; boundThis wins over any receiver; boundArgs are
     * spliced before call-time args. Collapsed at bind() time. */
    MFn* boundTarget;
    MValue boundThis;
    MValue boundArgs;   /* M_UNDEFINED or an m_arr_value of partials */
    uint8_t level;      /* integrity level : 0 extensible,
                         * 1 sealed, 2 frozen — ordinary-object
                         * semantics for functions, stored in the
                         * collector object so a freed address can
                         * never alias a fresh function */
    /* residents only (MFN_NATIVE with no boundTarget): the resolved
     * native entry fn, minted once — the invoke path calls it directly
     * with no segment walk (rung 2). Trampolines and closures
     * mint it null; call_native fatals on a null rather than guessing,
     * because an unwrapped fn is never either (bound_unwrap's collapse
     * owns that invariant). Never traced: a plain C pointer. */
    NativeFn natfn;
    /* the toString span [srcStart, srcEnd) — byte offsets into
     * the borrowed root source (Program.src, kept alive by the one-shot
     * process). null for natives/bound trampolines (they print the
     * `function … { [native code] }` forms instead). Borrowed, never
     * freed by the fn finalizer */
    const char* srcText;
    uint32_t srcStart;
    uint32_t srcEnd;
    /* the [[HomeObject]] — the object a super reference
     * resolves against (the class methods object / the class ctor for
     * static members / the object literal for literal methods; null
     * (M_UNDEFINED) elsewhere). An MValue: the methods object is an
     * ordinary GC object and must stay alive with its methods.
     * M_UNDEFINED for natives, bound trampolines and non-method
     * closures. Traced as a GC root via roots_fn. */
    MValue home;
    /* tier (deviations §32): the private-name brand chain minted by the
     * nearest enclosing class evaluation at this closure's mint
     * (OP_CLOSURE): this evaluation's node, else the minting unit's
     * chain (arrow / nested literal / plain function minted elsewhere
     * inherits it). Raw C pointer — BrandNode never holds MValues, is
     * immutable and immortal; null elsewhere. Resolution walks the
     * chain nearest-first. */
    BrandNode* brands;
    MUpvalue* up[];
};

/* the VM state itself — the full definition moves here so vm-async.c's
 * resume machinery can read and rebuild frames */
typedef struct VM {
    MValue stack[STACK_MAX];
    uint32_t sp;

    Program* root; /* the whole module */
    Program* unit; /* code + pool currently executing */
    uint32_t base; /* current frame's locals base */
    MFn* fn;       /* current frame's closure; null for the program frame */
    MValue thisVal;
    /* the receiver of a parenthesized member reference — the spill slot
     * for spec Reference transparency (13.2.14): OP_SPILL_BASE records
     * the base's value and index here; OP_INSERT_REF restores it into
     * the ordinary [receiver, callee] layout at the enclosing ')'.
     * A GC root (roots_vm) so arg evaluation can never collect it */
    MValue refBase;
    MValue refKey; /* the spilled member reference's property key —
                    * set by OP_STASH_KEY[_STACK], consumed by
                    * OP_DELETE_REF when an enclosing `delete` targets
                    * a parenthesized reference. A GC root like refBase */
    uint32_t refDepth; /* the stack index of the spill's TOS at spill time */

    Frame frames[FRAMES_MAX];
    uint32_t fcount;

    /* tier (deviations §32): the per-evaluation private-name runtime id
     * source. Declaration-site ids (Program.privIdCounter) stay dense
     * per program; runtime ids start at 0x10000000 so they never alias
     * a declaration id, and hidden keys always encode them — one wire
     * format, no collisions across evaluations */
    uint32_t privBrandCounter;

    MUpvalue* openUpvalues; /* canonical shared cells, any frame */

    /* the global environment: real objects materialized at startup */
    MValue globals[80]; /* the kGlobals capacity bound (vm_check) */
    uint32_t nGlobals;

    /* exception handling (see m_throw): a chain of setjmp checkpoints,
     * innermost first — one per exec() level. resumePc is where the
     * claimed handler resumes; resumeFrame covers bounds/asserts. */
    struct MCheckpoint* checkpointHead;
    uint32_t resumeFrame; /* 1-based frames[] count of the claimed frame */
    uint32_t resumePc;    /* absolute instruction index to resume at      */

    /* promise machinery state (see m_call_absorbing and the drain) */
    int absorbTag;          /* 0: absorbed normally, 1: exception absorbed */
    int absorbRequested;    /* claimed handler was an absorb boundary      */
    struct MReaction* currentReaction; /* reaction being run right now     */
    int asyncReturnPending; /* a throw was converted into an async-promise
                               return : the boundary exec that
                               owns the frame hands the promise back     */
    /* — the entry frame's top-level await: */
    int progSuspended;     /* 1 while frames[0] is parked on a reaction */
    int inTopContinuation; /* the exec running right now is a resumed
                             entry frame: its OP_HALT must not run the
                             end sequence (the driver owns that)       */
    struct MReaction* topAwaitRoot; /* the parked frame's reaction, held
                             as a GC root so an otherwise-unreferenced
                             awaited promise cannot be collected out
                             from under the waiting program        */

    MValue importMeta;   /* cached import.meta ({url}); M_UNDEFINED until used */

    /* — the one shared Generator prototype: every generator face
     * object chains to it (next/return/throw/@@iterator/toStringTag),
     * so getOwnPropertyNames faces stay empty (node-true) and the
     * method identities are shared. A GC root (roots_vm). */
    struct MObject* genProto;
    struct MObject* agenProto; /*    the shared AsyncGenerator
                                  prototype, the async faces' chain head */

    /* — the internal Function stratum: the family prototype
     * objects (%GeneratorFunction.prototype% etc.). The
     * %Function.prototype% native itself rides the registry cache and
     * is recovered via m_fn_stratum_fp(). GC roots (roots_vm). */
    struct MObject* genFnProto;    /* %GeneratorFunction.prototype% */
    struct MObject* asyncFnProto;  /* %AsyncFunction.prototype% */
    struct MObject* asyncGenFnProto; /* %AsyncGeneratorFunction.prototype% */
    struct MFn* fnStratumFP;       /* the %Function.prototype% native */

    /* the construct-call marker for natives : OP_NEW and
     * super() set it around call_native, and back to 0 on exit. The
     * Date native reads it to tell "construct with a fresh carrier"
     * (thisv is the new object to fill, the derived class's methods
     * object as proto) from Date() plain-call (return String(now)) */
    int nativeConstruct;
} VM;


/* engine-internal entry points both TUs reach (defined in vm-async.c;
 * deliberately kept off vm.h — nothing else in the tree may call these) */
MSuspend* suspend_capture(VM* vm, uint32_t resumePc);
MSuspend* gen_capture(VM* vm, uint32_t floor, uint32_t resumePc, uint32_t thunkPc);
void suspend_free(MSuspend* s);
void trace_gen(void* self);
void gen_spans_mark_done(VM* vm, uint32_t floor);
const char* fn_up_name(VM* vm, MFn* fn, uint32_t i);
void ag_drain_done(VM* vm, MGenerator* g);
void ag_resolve_req(VM* vm, MPromise* p, MValue value, int done);
MValue m_gen_new(struct VM* vm, MValue fnv, MValue thisv, MValue args, int isAsync);

/* engine-internal faces of the interpreter core vm.c still owns —
 * the resume machinery calls back into exec / the shared helpers */
void push(VM* vm, MValue v);
void close_upvalues(VM* vm, uint32_t fromAbs);
MValue exec_impl_at(VM* vm, uint32_t frameFloor, uint32_t startPc, int haveThrow, MValue throwV);
int is_native_call(MFn* f);
PlainProto* plain_proto_find(MFn* f);
MValue plain_proto_value(VM* vm, MFn* f);
void mint_proto_link(VM* vm, struct MObject* fresh, MValue protoVal);
int value_is_object_like(MValue v);

/* — the property tier (vm-props.c): the receiver-decorated set/get
 * family the dispatch loop and the natives drive — plain, symbol,
 * index, function-receiver and super entry points — */
MValue get_fn_prop_recv(VM* vm, MValue receiver, MFn* f, MString* name);
MValue get_prop_recv(VM* vm, MValue receiver, MValue obj, MString* name);
void set_prop_recv(VM* vm, MValue receiver, MValue obj, MString* name, MValue val,
                 uint8_t forceAttrs);
void super_set_prop(VM* vm, MValue receiver, MValue base, MString* name,
                    MValue val, uint8_t forceAttrs);
MValue get_index_recv(VM* vm, MValue receiver, MValue obj, MValue key);
MValue symbol_get_recv(VM* vm, MValue receiver, MValue obj, MValue key);
void symbol_set_recv(VM* vm, MValue receiver, MValue obj, MValue key, MValue val,
                    uint8_t forceAttrs);

/* — vm.c implementation faces the property tier and the boot strata
 * share (defined in vm.c, declared here for vm-props.c / vm-boot.c):
 * the carrier/array named-set writers, the chain-hop walks, the
 * kind-dispatch and fn-stratum readers, and the registry index lane —
 * engine-private, never on vm.h */
void arr_ceiling_or_integrity(VM* vm, MArray* a, uint32_t idx);
int array_index_accessor_get(VM* vm, MValue self, MArray* a, uint32_t idx, MValue* out);
void array_named_set(VM* vm, MArray* a, MValue key, MValue receiver,
                     MValue val, uint8_t forceAttrs);
void carrier_named_set(VM* vm, MValue self, MValue key, MValue receiver,
                       MValue val, uint8_t forceAttrs);
int carrier_wire_present(MValue v);
int carrier_wire_value(MObject* named, MValue* out);
int chain_hop_records(MValue cur, MObject** out);
MObject* family_methods_proto(VM* vm, const char* globalName);
int fn_hop_owns_proto_slot(VM* vm, MFn* f);
MValue get_prop_walk(VM* vm, MValue receiver, MValue obj, MString* name);
int kind_proto_get(VM* vm, MValue original, MObject* start, MString* name, MValue* out);
MObject* kind_proto_obj(VM* vm, const char* globalName);
int fn_has_prototype_slot(const FnDef* def, const MFn* f);
double fn_length_value(VM* vm, MFn* f);
int name_is(MString* s, const char* lit);
int name_is_synth_face(MString* s);
MFn* m_native_fn_at_impl(VM* vm, uint32_t idx);
MValue prim_constructor(VM* vm, const char* ctorName);
int proto_hop_arr_set(VM* vm, MValue receiver, MArray* a, MValue key, MValue val);
void render_ordinary_set_blocker(MValue hop, char* buf, size_t bufLen);
void require_obj_readable(VM* vm, MValue obj, MString* name);
char* symbol_render(MValue key);
MValue symbol_value_walk(VM* vm, MValue receiver, MValue start, MValue key);
MValue ta_canonical_get(VM* vm, MTypedArray* t, MString* name);
MObject* ta_shared_proto(VM* vm);

/* the boot-minted singleton state the tiers read (defined in vm.c;
 * written at init_runtime time — see the one-shot law, internals.md) */
extern uint32_t sSegOff[MREG_COUNT];
extern PlainProto sPlainProtos[];
extern uint32_t sPlainProtoCount;

/* — the boot stratum (vm-boot.c) and its vm.c counterparts —
 * init_runtime drives the whole registry/intrinsic wiring; the
 * interpreter calls it once before exec. The singleton state it
 * writes lives in vm.c, extern here: the tier readers (props/boot)
 * and the exec arms share the boot-minted identities (one-shot law). */
void init_runtime(VM* vm);
extern int sSegsInited;
int native_is_call_only(const char* name);
int native_in_segment(MRegId id, const char* name);
int native_in_segment_str(MRegId id, MString* key);
MObject* iter_base_proto_create(VM* vm);
extern MFn* sTaIntrinsic;
extern MObject* sTaSharedProto;
extern MObject* sIterProtos[4];
extern MObject* sRegExpIterProto;
extern MObject* sIteratorBaseProto;
extern MObject* sAsyncIteratorBaseProto;
extern MObject* sIteratorHelperProto;
extern MObject* sWrapForValidIterProto;
extern MObject* sObjectProtoObj;
extern MValue sBootArrIter;
extern MValue sBootStrIter;

#endif /* MIKRO_VM_INTERNAL_H */
