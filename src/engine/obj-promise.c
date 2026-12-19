/* obj-promise.c — the promise tier (Promises, the microtask queue,
 * unhandled-rejection tracking, the per-tick unhandled law, the
 * promise-capability tier, NewPromiseCapability, the combinator
 * bootstrap), split from object.c (the strata table);
 * the corpus byte-diff pins behavior. Shared cross-stratum helpers live
 * in object-internal.h. */
#include "object.h"
#include "object-internal.h"
#include "gc.h"
#include "codec.h"
#include "vm.h"
#include "host.h"

/* events.h's unhandledRejection policy faces, declared locally — the
 * engine tier must not include runtime headers (the canonical
 * prototype lives in events.h; the unhandled-rejection tracker is
 * the only consumer in this file) */
int m_ee_emit_n_handled(VM* vm, MValue emitter, const char* event, MValue* args, uint32_t argc);

/* the plain-shape protector's residents (definitions sit with the
 * read law, near native_promise_then; roots_jobs marks them) */
static MString* sPlainCtorKey;
static MObject* sPlainPromiseProto;
static int sPlainReady;
#include <math.h>

/* — Promises — */

static void promise_append_reaction(MPromise* p, MReaction* r);

MPromise* m_promise_new(void) {
    MPromise* p = gc_alloc(GC_PROMISE, sizeof *p);
    if (!p) m_fatal("out of memory");
    p->state = 0;
    p->value = M_UNDEFINED;
    p->reactions = NULL;
    p->allResults = NULL;
    p->allRemaining = 0;
    p->allMode = 0;
    p->named = NULL;
    p->noExtend = 0;
    p->proto = NULL;
    return p;
}

int m_promise_is(MValue v) { return m_is_promise(v); }

/* [[Resolve]](thenable), shared by every adoption site: the outer
 * promise follows the inner one — same outcome, same value. A pending
 * inner gets a bare pass-through reaction that carries its outcome
 * verbatim into the outer. */
/* the reaction flavor fields every creation site must zero-init (the
 * thenable tier: thenableCall, finRecover/origState/origValue).
 * M_UNDEFINED is not bit-zero, so flavor MValues get explicit init. */
static void reaction_flavor_zero(MReaction* r) {
    r->thenableCall = 0;
    r->finRecover = 0;
    r->origState = 0;
    r->tnThen = r->tnThis = r->tnRes = r->tnRej = M_UNDEFINED;
    r->origValue = M_UNDEFINED;
    r->capResolve = r->capReject = M_UNDEFINED;
    r->customCap = 0;
}

static MValue m_obj_get_key(MObject* o, const char* key);
static double m_obj_get_num(MObject* o, const char* key);
static void m_obj_set_key(MObject* o, const char* key, MValue v);

/* the executor's resolver pair, factored out of the ctor: the pair is
 * bound to its promise as a spliced first argument, so a resolver
 * always settles the promise it was minted for, at any call site, in
 * any tick. The thenable tier reuses it for the (resolve, reject)
 * passed to a then method. */
void m_promise_resolvers(struct VM* vm, MPromise* p,
                         MValue* outRes, MValue* outRej) {
    MValue bindArgs[2];
    /* the spec's shared [[AlreadyResolved]] record — one record per
     * (resolve, reject) pair; the first call of either function
     * latches it and the other becomes a no-op. It rides the bound
     * `this` (the resolvers ignore it otherwise) so the bound faces
     * keep their node-true synthesized length */
    MObject* rec = m_object_new();
    m_obj_set_key(rec, "called", m_number_value(0));
    bindArgs[0] = m_obj_value(rec);
    bindArgs[1] = m_promise_value(p);
    *outRes = m_fn_bind(vm, m_fn_value(m_native_fn_at(
                vm, m_registry_offset(MREG_PROMISE_INTERNAL, 1))),
                        bindArgs, 2);
    *outRej = m_fn_bind(vm, m_fn_value(m_native_fn_at(
                vm, m_registry_offset(MREG_PROMISE_INTERNAL, 2))),
                        bindArgs, 2);
}

/* the read-then native (thenable tier): runs the spec
 * PromiseResolve `then` check under absorb, so a throwing getter
 * becomes a rejection (IfAbruptRejectPromise) instead of an escape. */
static MValue native_promise_read_then(VM* vm, MValue thisv,
                                       MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 1) return M_UNDEFINED;
    return m_vm_get_prop(vm, args[0], "then");
}

static void promise_enqueue(MPromise* p, MReaction* r); /* queue, below */

void m_promise_adopt(struct VM* vm, MPromise* outer, MPromise* inner) {
    m_promise_mark_handled(vm, inner);
    if (outer == inner) {
        /* spec [[Resolve]] self-detection: a promise resolved with itself
         * must reject with TypeError — otherwise the promise's own
         * adopt reaction is attached to itself and never settles,
         * a silent self-deadlock */
        m_promise_settle(vm, outer, 2,
            m_error_value(vm, "TypeError",
                          "Chaining cycle detected for promise #<Promise>"));
        return;
    }
    if (inner->state == 1 || inner->state == 2) {
        /* a settled inner still travels node's PromiseResolve pair:
         * two queued jobs sit between the resolution and the target's
         * settlement. Same two-hop wrap chain the
         * finally recovery uses: one machine, one law. */
        MPromise* wrap1 = m_promise_new();
        MPromise* wrap2 = m_promise_new();
        m_promise_adopt(vm, wrap2, wrap1); /* pending chain: job 2 */
        m_promise_adopt(vm, outer, wrap2);  /* job 1 */
        m_promise_settle(vm, wrap1, inner->state, inner->value);
        return;
    }
    MReaction* adopt = gc_alloc(GC_REACTION, sizeof *adopt);
    adopt->next = NULL;
    adopt->onF = M_UNDEFINED;
    adopt->onR = M_UNDEFINED;
    adopt->target = m_promise_value(outer);
    adopt->index = 0;
    adopt->passthrough = 1;
    adopt->internal = 0;
    adopt->suspend = NULL;
    reaction_flavor_zero(adopt);
    promise_append_reaction(inner, adopt);
}

static void promise_enqueue(MPromise* p, MReaction* r);

/* Attach an await continuation to a promise (; extends
 * it past pending promises). The record rides the ordinary reaction
 * machinery, so the continuation resumes as a FIFO microtask exactly
 * when node's await does: still-pending promises hold it on their
 * reaction list until settlement enqueues it; already-settled promises
 * enqueue it right now for the next drain. Returns the reaction: the
 * entry-frame arm holds it as a VM root (an awaited promise
 * nothing else references must not be collected while the whole
 * program waits on it). */
struct MReaction* m_promise_await_suspend(VM* vm, MPromise* p,
                                          struct MSuspend* s) {
    (void)vm;
    MReaction* r = gc_alloc(GC_REACTION, sizeof *r);
    r->next = NULL;
    r->onF = r->onR = M_UNDEFINED;
    r->target = m_promise_value(p); /* GC anchor; never settled from here */
    r->index = 0;
    r->passthrough = 0;
    r->internal = 0;
    r->suspend = s;
    reaction_flavor_zero(r);
    if (p->state == 0)
        promise_append_reaction(p, r);
    else
        promise_enqueue(p, r); /* settled: the continuation is a job now */
    return r;
}

/* The spec PromiseResolveThenableJob (thenable tier): the
 * thenable's `then` method call runs as one queued microtask (the
 * property read already happened synchronously at the await — node's
 * own split, probed against node: a throwing getter rejects before any
 * thenable job runs). The job carries the wrap promise's (resolve,
 * reject) pair; a throw inside `then` rejects the wrap. */
void m_promise_thenable_job(VM* vm, MPromise* wrap, MValue thenFn,
                            MValue thisv) {
    MValue res, rej;
    m_promise_resolvers(vm, wrap, &res, &rej);
    MReaction* r = gc_alloc(GC_REACTION, sizeof *r);
    r->next = NULL;
    r->onF = r->onR = M_UNDEFINED;
    r->target = m_promise_value(wrap);
    r->index = 0;
    r->passthrough = 0;
    r->internal = 0;
    r->suspend = NULL;
    reaction_flavor_zero(r);
    r->thenableCall = 1;
    r->tnThen = thenFn;
    r->tnThis = thisv;
    r->tnRes = res;
    r->tnRej = rej;
    promise_enqueue(wrap, r);
}

/* Run one reaction: call its handler (absorbing exceptions into
 * rejections) and settle its target with the outcome. */
/* the finally recovery: the trigger's outcome re-enters the chain two
 * microtask jobs later, matching node's PromiseResolve recovery hop
 * pair. Two pending wrappers chained by
 * adopt produce exactly two queued passthrough jobs; the settle queues
 * the first, its body settles the second (queueing the second job),
 * and the second settles the finally target. */
static void promise_finally_recover(struct VM* vm, MPromise* target,
                                     uint8_t state, MValue value) {
    MPromise* wrapA = m_promise_new();
    MPromise* wrapB = m_promise_new();
    m_promise_adopt(vm, wrapB, wrapA);   /* pending chain: job 2 */
    m_promise_adopt(vm, target, wrapB);  /* job 1 */
    m_promise_settle(vm, wrapA, state, value);
}

/* one recovery job instead of two: used when the finally callback
 * returned a promise, because that promise's adoption already consumed
 * the first hop (the whole chain is two jobs past the
 * callback, same as the plain recovery). */
static void promise_finally_recover_one(struct VM* vm, MPromise* target,
                                        uint8_t state, MValue value) {
    MPromise* wrap = m_promise_new();
    m_promise_adopt(vm, target, wrap); /* pending: attaches the reaction */
    m_promise_settle(vm, wrap, state, value); /* queues the one job */
}

/* the recover reaction's fulfill native: the finally callback's
 * returned promise fulfilled — its value is discarded (finally
 * returning Promise.resolve(9) keeps the trigger's 3); recover the
 * finally trigger's original outcome, one job out. */
static MValue native_promise_fin_recover(VM* vm, MValue thisv,
                                         MValue* args, uint32_t argc) {
    (void)thisv; (void)argc; (void)args;
    MReaction* r = m_vm_current_reaction(vm);
    if (!r || !r->finRecover) return M_UNDEFINED;
    promise_finally_recover_one(vm, m_as_promise(r->target),
                                r->origState, r->origValue);
    return M_UNDEFINED;
}

/* the recover reaction's reject native: the finally callback's returned
 * promise rejected — its reason (the absorbing call's argument)
 * replaces the recovered outcome (finR-rejected carries the
 * returned promise's boom). Recover that reason, one job out. */
static MValue native_promise_fin_recover_rej(VM* vm, MValue thisv,
                                             MValue* args, uint32_t argc) {
    (void)thisv;
    MReaction* r = m_vm_current_reaction(vm);
    if (!r || !r->finRecover || argc < 1) return M_UNDEFINED;
    promise_finally_recover_one(vm, m_as_promise(r->target), 2, args[0]);
    return M_UNDEFINED;
}

/* the reaction-target settle law (spec PerformPromiseThen /
 * PromiseReactionJob) — a reaction whose target is an engine MPromise
 * settles it directly (the byte-identical fast path every existing
 * lane uses); a reaction bound to a custom SpeciesConstructor capability
 * (native_promise_then's non-%Promise% mint) settles through
 * the capability's Resolve/Reject callables — Call(capability.[[Resolve]]/
 * [[Reject]], undefined, «outcome») — the box itself runs the full
 * resolution-adoption law (SameValue self-check, Get(res, "then") under
 * absorb, thenable job, else fulfill) so no adoption work happens here. */
static void settle_reaction_target(struct VM* vm, MReaction* r,
                                   uint8_t state, MValue v) {
    if (r->customCap) {
        MValue fn = state == 1 ? r->capResolve : r->capReject;
        int threw = 0;
        (void)m_call_absorbing(vm, fn, v, &threw);
        return;
    }
    m_promise_settle(vm, m_as_promise(r->target), state, v);
}

static void promise_run_reaction(struct VM* vm, MPromise* p, MReaction* r) {
    if (r->suspend) {
        /* an await continuation : the trigger's outcome decides
         * how the body resumes — value pushed, or reason thrown at the
         * await site. No handler call, no target settlement here. */
        struct MSuspend* s = r->suspend;
        r->suspend = NULL;
        reaction_flavor_zero(r);
        m_vm_note_reaction_fired(vm, r); /* clears the parked-entry root */
        m_suspend_resume(vm, s, p->state, p->value);
        return;
    }
    if (r->thenableCall) {
        /* the PromiseResolveThenableJob: call the thenable's `then` with
         * the wrap's (resolve, reject); a throw rejects the wrap
         * (IfAbruptRejectPromise). No handler settlement to do — the
         * resolvers own the wrap's fate. */
        int threw = 0;
        MValue resv = m_call_absorbing_this2(vm, r->tnThen, r->tnThis,
                                             r->tnRes, r->tnRej, &threw);
        if (threw) {
            /* spec NewPromiseResolveThenableJob: the abrupt travels
             * through the job's reject resolver — a latched pair
             * (resolve was already called) swallows it */
            int t2 = 0;
            (void)m_call_absorbing(vm, r->tnRej, resv, &t2);
        }
        return;
    }
    MValue handler = p->state == 1 ? r->onF : r->onR;
    if (handler == M_UNDEFINED) {
        /* no handler for this outcome: propagate unchanged */
        settle_reaction_target(vm, r, p->state, p->value);
        return;
    }
    /* bracket the handler invocation: natives such as Promise.all's
     * collector read vm->currentReaction to learn which reaction they
     * belong to */
    MReaction* savedR = m_vm_current_reaction(vm);
    m_vm_set_current_reaction(vm, r);
    int threw = 0;
    MValue res = m_call_absorbing(vm, handler, p->value, &threw);
    m_vm_set_current_reaction(vm, savedR);
    if (r->customCap) {
        /* the user-capability lane — the outcome travels the
         * capability box whole (handler result on fulfillment, the
         * handler's abrupt on rejection); the box runs the full
         * adoption law, exactly this lane's performPromiseThen */
        settle_reaction_target(vm, r, threw ? 2 : 1, res);
        return;
    }
    if (threw) {
        settle_reaction_target(vm, r, 2, res);
        return;
    }
    if (r->internal) {
        /* the handler owns settlement (Promise.all's collector): it
         * settles the target itself at zero remaining */
    } else if (r->passthrough) {
        /* finally — post-handler (spec .finally, node-probed):
         * 1. If the callback returned a promise, that promise is
         * awaited: its rejection replaces the recovered outcome;
         * its fulfillment value is discarded (finally returning
         * Promise.resolve(9) keeps the trigger's 3).
         * 2. The recovered outcome travels through two microtask jobs
         * (node's PromiseResolve recovery hop pair).
         * Adopt-passthrough reactions (both handlers
         * undefined) never reach this arm — they propagate. */
        if (r->customCap) { settle_reaction_target(vm, r, p->state, p->value); return; }
        MPromise* tgt = m_as_promise(r->target);
        if (m_is_promise(res)) {
            MReaction* rec = gc_alloc(GC_REACTION, sizeof *rec);
            rec->next = NULL;
            rec->onF = m_fn_value(m_native_fn_at(
                vm, m_registry_offset(MREG_PROMISE_INTERNAL, 3)));
            rec->onR = m_fn_value(m_native_fn_at(
                vm, m_registry_offset(MREG_PROMISE_INTERNAL, 4)));
            rec->target = r->target;
            rec->index = 0;
            rec->passthrough = 0;
            rec->internal = 1; /* the recover natives settle the target */
            rec->suspend = NULL;
            reaction_flavor_zero(rec);
            rec->finRecover = 1;
            rec->origState = p->state; /* the outcome being recovered */
            rec->origValue = p->value;
            MPromise* inner = m_as_promise(res);
            m_promise_mark_handled(vm, inner);
            if (inner->state == 0) promise_append_reaction(inner, rec);
            else promise_enqueue(inner, rec);
        } else {
            promise_finally_recover(vm, tgt, p->state, p->value);
        }
    } else if (spec_is_object(res)) {
        /* the handler's return travels the full [[Resolve]](resolution)
         * law — a thenable (incl. a promise instance whose `then` was
         * overridden, and a poisoned-then object) enqueues the thenable
         * job driving the target; a Get abrupt rejects it with the
         * abrupt value. Same law as the resolving functions: the
         * SameValue self-check first, then the Get under absorb
         * (the resolve-pending/settled-...-cstm-then rows pin it) */
        MPromise* tgt = m_as_promise(r->target);
        if (res == r->target) {
            m_promise_settle(vm, tgt, 2,
                m_error_value(vm, "TypeError",
                    "Chaining cycle detected for promise #<Promise>"));
            return;
        }
        int gthrew = 0;
        MValue tv = m_call_absorbing(vm,
            m_fn_value(m_native_fn_at(vm,
                m_registry_offset(MREG_PROMISE_INTERNAL, 5))),
            res, &gthrew);
        if (gthrew) { m_promise_settle(vm, tgt, 2, tv); return; }
        if (m_is_fn(tv)) { m_promise_thenable_job(vm, tgt, tv, res); return; }
        m_promise_settle(vm, tgt, 1, res);
    } else {
        m_promise_settle(vm, m_as_promise(r->target), 1, res);
    }
}

/* — the microtask queue —
 *
 * Settlement stays synchronous (state is final at the resolve/reject
 * site), but reaction handlers do not drain inline: settle() and the
 * settled arm of then/finally enqueue (trigger, reaction) jobs here,
 * and they run FIFO at the spec's boundaries — before the loop's
 * first poll at script end, and after every loop callback (timer, io).
 *
 * Remaining deviations: species/subclassing is out of profile (a
 * class extending Promise constructs; the species machinery and
 * subclass statics are not installed), Promise.race/any/allSettled/try
 * are absent, and the unhandled/handled warning texts are
 * engine-defined.
 *
 * Job runs are iterative: a reaction may settle further promises and
 * enqueue more jobs with no C-stack growth. The cap guards
 * pending-at-once (memory) only; a runaway self-feeding chain is a
 * visible hang owned by the supervisor's wall budget. */
typedef struct MJob {
    MValue trigger;      /* the settled promise, as a value (queue root) */
    MReaction* reaction; /* its reaction; garbage once run */
    struct MJob* next;
} MJob;
static MJob* sJobsHead;
static MJob* sJobsTail;
static uint32_t sJobsPending; /* the alive count, for the memory cap */
#define JOBS_CAP_PENDING (1u << 24) /* 16M pending-at-once: memory guard */

static void m_promise_sweep_unhandled(struct VM* vm); /* tick law below */

static void promise_enqueue(MPromise* p, MReaction* r) {
    /* the pending-at-once cap: a memory guard, not a runaway guard —
     * a legit loop can queue millions of jobs before any drain
     * boundary (millions of jobs in one script pass — node 26 drains
     * them clean). A runaway self-feeding chain
     * keeps the alive count at 1-2 forever and is a visible hang,
     * owned by the supervisor's wall budget the way an infinite loop
     * anywhere is. */
    if (sJobsPending == JOBS_CAP_PENDING)
        m_fatal("microtask queue too long (more than %u jobs "
                "pending at once)", JOBS_CAP_PENDING);
    MJob* j = malloc(sizeof *j);
    if (!j) m_fatal("out of memory");
    sJobsPending++;
    j->trigger = m_promise_value(p);
    j->reaction = r;
    j->next = NULL;
    if (sJobsTail) sJobsTail->next = j; else sJobsHead = j;
    sJobsTail = j;
}

int m_jobs_pending(void) { return sJobsHead != NULL; }

/* the finalization delivery queue — (callback, held) pairs in
 * registration order; populated by the GC's post-mark observer and
 * emptied by m_cleanup_drain at the start of every microtask drain
 * that follows the collecting cycle (never synchronous, never same-
 * drain — V8's law, the deterministic form) */
MCleanup *sCleanupHead, *sCleanupTail;

/* the nextTick queue — node's priority lane. Ticks
 * outrank promise reactions at every drain point (script end, every
 * timer/io callback), drain fully FIFO including re-entrant additions,
 * and forward their callback arguments exactly like the timer family;
 * ticks enqueued during the promise lane wait for the lane to empty
 * first (node's exact 21-row ordering matrix) */
typedef struct MNextTick {
    MValue cb;
    MValue args[12];
    uint32_t nargs;
    struct MNextTick* next;
} MNextTick;
static MNextTick *sNextTickHead, *sNextTickTail;

/* node's validateFunction family — the ERR_INVALID_ARG_TYPE
 * texts (node: number 5 -> "Received type number (5)", string
 * quoted, boolean, symbol, bare null/undefined, arrays and objects
 * "an instance of ...") */
static void require_function_callback(VM* vm, MValue v) {
    if (m_is_fn(v)) return;
    if (v == M_NULL)
        m_throw_named(vm, "TypeError",
                      "The \"callback\" argument must be of type function. "
                      "Received null");
    if (v == M_UNDEFINED)
        m_throw_named(vm, "TypeError",
                      "The \"callback\" argument must be of type function. "
                      "Received undefined");
    MString* s = m_value_string(v);
    char* raw = m_str_utf8dup(s);
    if (m_is_number(v))
        m_throw_named(vm, "TypeError",
                      "The \"callback\" argument must be of type function. "
                      "Received type number (%s)", raw);
    if (m_is_string(v))
        m_throw_named(vm, "TypeError",
                      "The \"callback\" argument must be of type function. "
                      "Received type string ('%s')", raw);
    if (v == M_TRUE || v == M_FALSE)
        m_throw_named(vm, "TypeError",
                      "The \"callback\" argument must be of type function. "
                      "Received type boolean (%s)", raw);
    if (m_is_obj(v))
        m_throw_named(vm, "TypeError",
                      "The \"callback\" argument must be of type function. "
                      "Received an instance of Object");
    if (m_is_arr(v))
        m_throw_named(vm, "TypeError",
                      "The \"callback\" argument must be of type function. "
                      "Received an instance of Array");
    if (m_is_sym(v))
        m_throw_named(vm, "TypeError",
                      "The \"callback\" argument must be of type function. "
                      "Received type symbol (%s)", raw);
    m_throw_named(vm, "TypeError",
                  "The \"callback\" argument must be of type function. "
                  "Received type %s", raw);
}

static void nexttick_push(MValue cb, MValue* args, uint32_t nargs) {
    MNextTick* t = malloc(sizeof(MNextTick));
    if (!t) m_fatal("out of memory");
    t->cb = cb;
    t->nargs = nargs > 12 ? 12 : nargs; /* the slice bound, beyond any probed usage */
    for (uint32_t i = 0; i < t->nargs; i++) t->args[i] = args[i];
    t->next = NULL;
    if (sNextTickTail) sNextTickTail->next = t;
    else sNextTickHead = t;
    sNextTickTail = t;
}

/* process.nextTick — the priority-lane enqueue (registered on the
 * process object through kProcessNatives; the extern lets host.c's
 * table name it while the queue machinery stays object.c-local) */
MValue native_process_next_tick(VM* vm, MValue thisv, MValue* args,
                                uint32_t argc) {
    (void)vm; (void)thisv;
    require_function_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    if (argc > 1) nexttick_push(args[0], args + 1, argc - 1);
    else nexttick_push(args[0], NULL, 0);
    return M_UNDEFINED;
}

/* queueMicrotask — the promise lane, FIFO with the reaction queue
 * (node's law: the two lanes differ only in priority): a fresh
 * resolved promise whose .then reaction lands at the queue's tail */
MValue native_queue_microtask(VM* vm, MValue thisv, MValue* args,
                              uint32_t argc) {
    (void)thisv;
    require_function_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MPromise* p = m_promise_new();
    m_promise_settle(vm, p, 1, M_UNDEFINED);
    MValue argv[2] = {argc > 0 ? args[0] : M_UNDEFINED, M_UNDEFINED};
    /* the settled-resolved .then path enqueues the FIFO job — the
     * same reaction the promise lane runs */
    {
        MValue pv = m_promise_value(p);
        MPromise* pp = m_as_promise(pv);
        m_promise_mark_handled(vm, pp);
        MReaction* r = gc_alloc(GC_REACTION, sizeof *r);
        r->next = NULL;
        r->onF = argv[0];
        r->onR = M_UNDEFINED;
        r->target = m_promise_value(m_promise_new());
        r->index = 0;
        r->passthrough = 0;
        r->internal = 0;
        r->suspend = NULL;
        reaction_flavor_zero(r);
        promise_enqueue(pp, r); /* settled: a FIFO job at the next drain */
    }
    return M_UNDEFINED;
}

static const MNativeEntry kQueueMicrotaskNatives[] = {
    {"queueMicrotask", native_queue_microtask},
};

const MNativeEntry* m_queue_microtask_natives(uint32_t* count) {
    *count = sizeof kQueueMicrotaskNatives / sizeof kQueueMicrotaskNatives[0];
    return kQueueMicrotaskNatives;
}

void m_jobs_drain(struct VM* vm) {
    /* the finalization deliveries run at the start of the next
     * microtask drain after the collecting cycle — never synchronous,
     * never same-drain (V8's observed law; the deterministic form).
     * The callbacks may enqueue more jobs; the loop below drains them */
    if (sCleanupHead) m_cleanup_drain(vm);
    /* the two-lane law — the nextTick lane drains first and
     * fully (FIFO, re-entrant additions included), then the promise
     * lane fully; ticks added during the promise lane wait for its
     * empty and drain in the next pass. Both lanes empty: the drain
     * ends (the weak-edges boundary runs once, at the end
     * of the whole checkpoint, exactly as before) */
    for (;;) {
        while (sNextTickHead) {
            MNextTick* t = sNextTickHead;
            sNextTickHead = t->next;
            if (!sNextTickHead) sNextTickTail = NULL;
            int threw = 0;
            MValue ret = m_call_absorbing_va(vm, t->cb, t->args,
                                             t->nargs, &threw);
            free(t);
            /* an uncaught tick exception kills the process through
             * the same propagating path the timers use */
            if (threw) m_throw(vm, ret);
            gc_safe_point();
        }
        if (!sJobsHead) break;
        while (sJobsHead) {
            MJob* j = sJobsHead;
            sJobsHead = j->next;
            if (!sJobsHead) sJobsTail = NULL;
            sJobsPending--;
            MPromise* p = m_as_promise(j->trigger);
            MReaction* r = j->reaction;
            free(j);
            /* a settled queue: p is past m_promise_settle's guard run, its
             * state and value are immutable for the rest of its life */
            promise_run_reaction(vm, p, r);
            /* every reaction is a complete JS execution unit: the
             * native frames of the reaction have returned, so no C
             * frame holds a slab pointer across this boundary — the
             * nextTick lane collects here too. A promise chain that
             * would otherwise never see a safe point between reactions
             * (one drain = the whole batch) now gets one per job; the
             * weak-edge and mark invariants are exactly the batch-end
             * ones */
            gc_safe_point();
        }
    }
    /* the tick boundary (thenable tier): node runs its
     * unhandled-rejection check here, at the end of every microtask
     * drain — script end, every timer/io callback — never only at
     * loop quiescence. A rejection standing unhandled at this point
     * fires unhandledRejection now (default mode: fatal here); a
     * later handler still functions and only draws the warning. */
    m_promise_sweep_unhandled(vm);
    /* the drain is the job boundary — the WeakRef keep-alive
     * list (ctor/deref targets, V8's until-end-of-job law) empties
     * here; the tick-granular approximation, documented in the row */
    m_weakref_job_boundary();
}

void roots_jobs(void) {
    for (MJob* j = sJobsHead; j; j = j->next) {
        gc_mark_v(j->trigger);
        gc_mark_any(j->reaction);
    }
    for (MNextTick* t = sNextTickHead; t; t = t->next) {
        gc_mark_v(t->cb);
        for (uint32_t i = 0; i < t->nargs; i++) gc_mark_v(t->args[i]);
    }
    /* the plain-shape protector's cached residents (non-moving heap:
     * the pointers never go stale, but a cycle must not sweep them) */
    if (sPlainCtorKey) gc_mark_any(sPlainCtorKey);
    if (sPlainPromiseProto) gc_mark_any(sPlainPromiseProto);
}

/* — unhandled-rejection tracking —
 * A promise rejected with no reactions attached is tentative-unhandled:
 * a later await/then/catch/finally/adopt/all may consume it. At loop
 * quiescence the survivors fire process's 'unhandledRejection' event,
 * and with no listener the default reports each and exits non-zero —
 * modern Node's throw mode, mikro-formatted. The registry is
 * append-only, bounded at 4096 entries (boot lifetime). */
MUnhandled* sUnhandledHead;
MUnhandled* sUnhandledTail; /* creation-order append */
static uint32_t sUnhandledCount;

static void unhandled_note(MPromise* p) {
    if (sUnhandledCount >= 4096) return; /* bound reached: untracked */
    MUnhandled* u = calloc(1, sizeof *u);
    if (!u) m_fatal("out of memory");
    u->p = p;
    u->next = NULL;
    /* append in creation order: the per-tick sweep fires in the
     * rejections' creation order — node's own order */
    if (sUnhandledTail) sUnhandledTail->next = u;
    else sUnhandledHead = u;
    sUnhandledTail = u;
    sUnhandledCount++;
}

void m_promise_mark_handled(VM* vm, MPromise* p) {
    for (MUnhandled* u = sUnhandledHead; u; u = u->next)
        if (u->p == p) {
            if (u->reported && !u->handled) {
                /* node's law: when an already-reported rejection is
                 * handled later, node fires the `rejectionHandled`
                 * event with the promise as the sole argument (no
                 * warning on stderr unless a listener asks for one —
                 * node byte-parity) */
                MValue args[1] = { m_promise_value(u->p) };
                MValue pv = m_vm_global_at(vm, host_global_index("process"));
                if (m_is_obj(pv))
                    (void)m_ee_emit_n_handled(vm, pv, "rejectionHandled",
                                              args, 1);
            }
            u->handled = 1;
            /* keep scanning: a duplicate note for the same promise
             * must not outlive the handler's mark (the sweep reads
             * `handled`, not identity) */
        }
}

/* — the per-tick unhandled law (thenable tier, node parity) —
 *
 * Node fires unhandledRejection at the end of the microtask drain
 * where the rejection stands unhandled: once at script end, then
 * after every timer/io callback's drain — not once at loop
 * quiescence. A handler attached later still works and only draws the
 * handled-asynchronously warning. Every m_jobs_drain ends here. */
static void m_promise_sweep_unhandled(struct VM* vm) {
    for (MUnhandled* u = sUnhandledHead; u; u = u->next) {
        if (u->handled || u->reported) continue;
        u->reported = 1;
        MValue args[2] = { u->p->value, m_promise_value(u->p) };
        MValue pv = m_vm_global_at(vm, host_global_index("process"));
        int fired = 0;
        if (m_is_obj(pv))
            fired = m_ee_emit_n_handled(vm, pv, "unhandledRejection", args, 2);
        if (!fired) {
            MValue v = u->p->value;
            if (m_is_obj(v)) {
                MValue n = m_object_get(m_as_obj(v),
                                        m_ptr_value(m_key_ascii("name")));
                MValue msg = m_object_get(m_as_obj(v),
                                          m_ptr_value(m_key_ascii("message")));
                char* ns = m_is_string(n) ? m_str_utf8dup(m_as_string(n)) : NULL;
                char* ms = m_is_string(msg) ? m_str_utf8dup(m_as_string(msg)) : NULL;
                if (ns && ms)
                    fprintf(stderr, "mikro: UnhandledPromiseRejection: %s: %s\n", ns, ms);
                else
                    fprintf(stderr, "mikro: UnhandledPromiseRejection: [object]\n");
            } else if (m_is_string(v)) {
                fprintf(stderr, "mikro: UnhandledPromiseRejection: %s\n",
                        m_str_utf8dup(m_as_string(v)));
            } else if (m_is_number(v)) {
                fprintf(stderr, "mikro: UnhandledPromiseRejection: %g\n",
                        m_as_double(v));
            } else {
                fprintf(stderr, "mikro: UnhandledPromiseRejection: %s\n",
                        v == M_NULL ? "null"
                        : v == M_UNDEFINED ? "undefined"
                        : v == M_TRUE ? "true" : "false");
            }
            /* node's default mode: an unhandled rejection with no
             * listener is fatal at the tick where it stands */
            exit(1);
        }
    }
}

void m_promise_drain_unhandled(VM* vm) {
    /* loop quiescence: every entry fired (or was handled) long ago on
     * the per-tick law; free the registry — the process is done. Run
     * the tick sweep once first as the belt-and-braces final check
     * (entries noted after the last drain would otherwise be muted). */
    m_promise_sweep_unhandled(vm);
    MUnhandled* u = sUnhandledHead;
    sUnhandledHead = NULL;
    sUnhandledTail = NULL;
    sUnhandledCount = 0;
    while (u) {
        MUnhandled* next = u->next;
        free(u);
        u = next;
    }
}


void m_promise_settle(struct VM* vm, MPromise* p, uint8_t state, MValue v) {
    (void)vm;
    if (p->state != 0) return; /* already settled; later settles ignored */
    if (state == 2 && !p->reactions) unhandled_note(p);
    p->state = state;
    p->value = v;
    /* the reaction list moves to the microtask queue wholesale: FIFO,
     * iterative, zero C-stack growth; the sweep reclaims the nodes
     * once the queue has run them */
    MReaction* r = p->reactions;
    p->reactions = NULL;
    while (r) {
        MReaction* next = r->next;
        promise_enqueue(p, r);
        r = next;
    }
}

static void promise_append_reaction(MPromise* p, MReaction* r) {
    if (p->reactions) {
        MReaction* tail = p->reactions;
        while (tail->next) tail = tail->next;
        tail->next = r;
    } else {
        p->reactions = r;
    }
}

/* — the promise-capability tier : forward declarations for the
 * capability helpers — their definitions live with the other promise
 * machinery further down, and native_promise_catch/finally above call
 * into them */
typedef struct {
    MObject* box;
    MValue promise, resolve, reject;
} MPromiseCap;
static int promise_capability(VM* vm, MValue C, MPromiseCap* out,
                              MValue* fail);
static int promise_resolve(VM* vm, MValue C, MValue x, MValue* out,
                           MValue* fail);
int spec_is_object(MValue v);
static MValue m_obj_get_key(MObject* o, const char* key);
static double m_obj_get_num(MObject* o, const char* key);
static MObject* m_obj_get_obj(MObject* o, const char* key);
static void m_obj_set_key(MObject* o, const char* key, MValue v);
static MObject* element_box_new(VM* vm, int kind, int rev, uint32_t index,
                                MObject* capBox);
static void cap_settle(VM* vm, MValue capResolve, MValue capReject,
                       MValue v);
static void cap_reject_swallow(VM* vm, MValue capReject, MValue v);
static void mb_defer_settle(VM* vm, MValue mbPromiseValue, uint8_t state,
                            MValue v);

/* the async-from-sync wrap — %AsyncFromSyncIteratorPrototype%.next()
 * for the for-await sync carriage. Spec-exact (25.1.4.2.1 + 25.1.4.4):
 * NewPromiseCapability(%Promise%) for the wrap, sync IteratorNext for the
 * raw result, IteratorComplete → IteratorValue (Gets under absorb, done
 * before value), PromiseResolve(%Promise%, value) — the poisoned
 * constructor getter fires synchronously at the boot (node-probed) —
 * resolving passed to this point via the capability's resolve — then the unwrap
 * native rides PerformPromiseThen onto the valueWrapper. The returned
 * MPromise is the wrap's promise — the for-await's OP_AWAIT suspends on it
 * exactly one hop per next(), node-true. Abrupt-rejection paths close the
 * iterator first (closeOnRejection is true for next()) then reject the
 * wrap with the original abrupt (IfAbruptRejectPromise). */
/* IfAbruptRejectPromise at the wrap's boot — reject the wrap
 * capability with the (original) abrupt value, no iterator close —
 * the spec closes only around the valueWrapper abrupt (done=false +
 * closeOnRejection) and via the onRejected reaction */
static MValue afor_wrap_reject(VM* vm, MValue wrapPromise,
                               MValue reject, MValue err) {
    int threw = 0;
    (void)m_call_absorbing(vm, reject, err, &threw);
    return wrapPromise;
}

/* the valueWrapper-abrupt close — IteratorClose(record,
 * ThrowCompletion(error)): read "return" under absorb (a poisoned
 * getter's error is discarded — the throw completion stands), call it
 * with no arguments, swallow everything, then reject the wrap with the
 * original abrupt value (the Close's ? completion is the throw) */
static MValue afor_wrap_reject_close(VM* vm, MValue iterV, MValue wrapPromise,
                                     MValue reject, MValue err) {
    int arthrew = 0;
    MValue retFn = read_prop_absorbing(vm, iterV, "return", &arthrew);
    if (!arthrew && m_is_fn(retFn)) {
        int threw = 0;
        (void)m_call_absorbing_this0(vm, retFn, iterV, &threw);
    }
    int threw = 0;
    (void)m_call_absorbing(vm, reject, err, &threw);
    return wrapPromise;
}

MValue m_afor_wrap(VM* vm, MValue iterV) {
    MPromiseCap wcap;
    MValue fail;
    int threw;
    MValue defCtor = m_vm_global_at(vm, host_global_index("Promise"));
    if (!promise_capability(vm, defCtor, &wcap, &fail))
        m_throw(vm, fail);
    /* GetMethod(syncIterator, "next") under absorb — a poisoned getter
     * (or an absent/non-callable next) rejects the wrap, no close —
     * IfAbruptRejectPromise (the record is the wrap's, not ours; the
     * for-await boot upstream holds $ait) */
    threw = 0;
    MValue nextFn = read_prop_absorbing(vm, iterV, "next", &threw);
    if (threw)
        return afor_wrap_reject(vm, wcap.promise, wcap.reject, nextFn);
    if (!m_is_fn(nextFn))
        return afor_wrap_reject(vm, wcap.promise, wcap.reject,
            m_error_value(vm, "TypeError",
                          "The iterator does not have a next method "
                          "(Mikro profile text)"));
    threw = 0;
    MValue r = m_call_absorbing_this0(vm, nextFn, iterV, &threw);
    if (threw)
        return afor_wrap_reject(vm, wcap.promise, wcap.reject, r);
    if (!spec_is_object(r))
        return afor_wrap_reject(vm, wcap.promise, wcap.reject,
            m_error_value(vm, "TypeError",
                          "Iterator result is not an object"));
    threw = 0;
    MValue doneV = read_prop_absorbing(vm, r, "done", &threw);
    if (threw)
        return afor_wrap_reject(vm, wcap.promise, wcap.reject, doneV);
    threw = 0;
    MValue valueV = read_prop_absorbing(vm, r, "value", &threw);
    if (threw)
        return afor_wrap_reject(vm, wcap.promise, wcap.reject, valueV);
    int doneFlag = m_truthy(doneV);
    MValue valueWrapper;
    if (m_is_promise(valueV)) {
        /* PromiseResolve(%Promise%, valueV) — Get(value, 'constructor')
         * fires synchronously here — the boot's observable law; a
         * poisoned getter rejects the wrap with the original abrupt,
         * IteratorClose first only when done is false (done is false
         * and closeOnRejection true) — otherwise the wrap rejects
         * directly (IfAbruptRejectPromise) */
        threw = 0;
        MValue ctor = read_prop_absorbing(vm, valueV, "constructor",
                                          &threw);
        if (threw) {
            if (!doneFlag)
                return afor_wrap_reject_close(vm, iterV, wcap.promise,
                                              wcap.reject, ctor);
            return afor_wrap_reject(vm, wcap.promise, wcap.reject, ctor);
        }
        if (ctor == defCtor) {
            valueWrapper = valueV; /* SameValue(x.constructor, C) — rides */
        } else {
            MPromiseCap cap2;
            MValue fail2;
            if (!promise_capability(vm, defCtor, &cap2, &fail2))
                m_throw(vm, fail2);
            int t3 = 0;
            (void)m_call_absorbing(vm, cap2.resolve, valueV, &t3);
            valueWrapper = cap2.promise;
        }
    } else {
        /* a non-promise value: the capability lane — no constructor
         * read (sec-promise-resolve reads only when IsPromise(x)) */
        MPromiseCap cap2;
        MValue fail2;
        if (!promise_capability(vm, defCtor, &cap2, &fail2))
            m_throw(vm, fail2);
        int t3 = 0;
        (void)m_call_absorbing(vm, cap2.resolve, valueV, &t3);
        valueWrapper = cap2.promise;
    }
    /* mint the unwrap box + PerformPromiseThen-by-hand onto the
     * valueWrapper (append to its reaction list) */
    MObject* ubox = m_object_new();
    m_obj_set_key(ubox, "done", doneFlag ? M_TRUE : M_FALSE);
    MValue fb = m_fn_value(m_native_fn_at(vm,
        m_registry_offset(MREG_PROMISE_INTERNAL, 12)));
    MValue afF = m_promise_bind_this(vm, fb, m_obj_value(ubox));
    MValue afR = M_UNDEFINED;
    if (!doneFlag) {
        MObject* cbox = m_object_new();
        m_obj_set_key(cbox, "ait", iterV);
        m_obj_set_key(cbox, "reject", wcap.reject);
        MValue cfb = m_fn_value(m_native_fn_at(vm,
            m_registry_offset(MREG_PROMISE_INTERNAL, 13)));
        afR = m_promise_bind_this(vm, cfb, m_obj_value(cbox));
    }
    MReaction* rr = gc_alloc(GC_REACTION, sizeof *rr);
    rr->next = NULL;
    rr->onF = afF;
    rr->onR = afR;
    rr->target = wcap.promise;
    rr->index = 0;
    rr->passthrough = 0;
    rr->internal = 0;
    rr->suspend = NULL;
    reaction_flavor_zero(rr);
    {
        MPromise* vw = m_as_promise(valueWrapper);
        m_promise_mark_handled(vm, vw); /* the wrap's reaction
                                           subscribes synchronously —
                                           the element rejection is
                                           handled, node-true        */
        if (vw->state != 0) promise_enqueue(vw, rr);
        else promise_append_reaction(vw, rr);
    }
    return wcap.promise;
}

/* the async-from-sync wrapper's unwrap native (the spec's
 * AsyncFromSyncIteratorContinuation) — returns a fresh plain
 * iterator-result object {value, done}; the PerformPromiseThen result
 * law in promise_run_reaction then settles the wrap capability with it
 * (spec unwrap closure → CreateIteratorResultObject). Bound to the
 * box {done} minted per next(). Internal arm — identity unobservable */
static MValue native_afor_wrap_unwrap(VM* vm, MValue thisv,
                                      MValue* args, uint32_t argc) {
    (void)vm;
    MObject* fb = m_is_obj(thisv) ? m_as_obj(thisv) : NULL;
    if (!fb) return M_UNDEFINED;
    int done = m_truthy(m_obj_get_key(fb, "done"));
    MValue value = argc >= 1 ? args[0] : M_UNDEFINED;
    MObject* fr = m_object_new();
    m_object_set(fr, m_ptr_value(m_key_ascii("value")), value);
    m_object_set(fr, m_ptr_value(m_key_ascii("done")),
                 done ? M_TRUE : M_FALSE);
    return m_obj_value(fr);
}

/* the spec's closeIterator on-rejected closure — IteratorClose
 * with a ThrowCompletion(error): call iterator.return() with no "value"
 * argument (its outcome is not observable — swallowed), then reject the
 * wrap capability with the original error. Bound to the box {ait, reject}
 * minted per next(). Internal arm */
static MValue native_afor_wrap_close(VM* vm, MValue thisv,
                                     MValue* args, uint32_t argc) {
    MObject* fb = m_is_obj(thisv) ? m_as_obj(thisv) : NULL;
    if (!fb) return M_UNDEFINED;
    MValue ait = m_obj_get_key(fb, "ait");
    MValue reject = m_obj_get_key(fb, "reject");
    MValue error = argc >= 1 ? args[0] : M_UNDEFINED;
    /* GetMethod(iterator, "return") — the abrupt is swallowed (the
     * pending ThrowCompletion stands: IteratorClose returns ? completion);
     * return() is called with no arguments (its outcome unobservable) */
    int arthrew = 0;
    MValue retFn = read_prop_absorbing(vm, ait, "return", &arthrew);
    if (!arthrew && m_is_fn(retFn)) {
        int threw = 0;
        (void)m_call_absorbing_this0(vm, retFn, ait, &threw);
    }
    int threw2 = 0;
    (void)m_call_absorbing(vm, reject, error, &threw2);
    return M_UNDEFINED;
}

/* sec-promise-resolve at adoption sites (the await and the
 * async-return lanes). Get(v, "constructor") under absorb — a poisoned
 * getter propagates in-process; SameValue(C, %Promise%) → rides;
 * anything else → NewPromiseCapability(%Promise%) + a Call(resolve, v)
 * (C is the fallback %Promise% — sec-promise-resolve never uses x's
 * constructor as the capability ctor). Returns the promise to suspend
 * on. */
MValue m_promise_resolve_value(VM* vm, MValue v) {
    if (!m_is_promise(v) && !spec_is_object(v)) {
        /* the primitive lane: not a promise, not an object — the
         * resolver's own law fulfills directly (no Get can run, no
         * thenable job can exist; spec PromiseResolve reads the
         * constructor only when IsPromise(x)). Mint + settle: the
         * capability kit's own outcome for this shape, one node. */
        MPromise* p = m_promise_new();
        m_promise_settle(vm, p, 1, v);
        return m_promise_value(p);
    }
    int athrew = 0;
    MValue ctor = read_prop_absorbing(vm, v, "constructor", &athrew);
    if (athrew) m_throw(vm, ctor);
    MValue defCtor = m_vm_global_at(vm, host_global_index("Promise"));
    if (ctor == defCtor)
        return v; /* SameValue(x.constructor, C) — rides */
    if (!m_is_promise(v)) {
        /* the object lane, inlined: the intrinsic resolver's own law —
         * one Get(x, "then") under absorb (the only observable step), a
         * callable then queues the thenable job on the fresh promise,
         * an abrupt rejects with it, anything else fulfills. The
         * capability mint + Call(resolve, v) produced exactly this,
         * transitively, with a box, a record, two binds and two arrays
         * attached per adoption — none of which anything can observe. */
        MPromise* p = m_promise_new();
        int gthrew = 0;
        MValue tv = m_call_absorbing(vm,
            m_fn_value(m_native_fn_at(vm,
                m_registry_offset(MREG_PROMISE_INTERNAL, 5))),
            v, &gthrew);
        if (gthrew) {
            m_promise_settle(vm, p, 2, tv);
        } else if (m_is_fn(tv)) {
            m_promise_thenable_job(vm, p, tv, v);
        } else {
            m_promise_settle(vm, p, 1, v);
        }
        return m_promise_value(p);
    }
    MPromiseCap cap;
    MValue fail;
    if (!promise_capability(vm, defCtor, &cap, &fail))
        m_throw(vm, fail);
    int threw = 0;
    (void)m_call_absorbing(vm, cap.resolve, v, &threw);
    return cap.promise;
}

/* the capture twin of m_promise_resolve_value (follow-through
 * for the remainder): AsyncGeneratorAwaitReturn (suspendedStart
 * and completed states) must complete the awaiting-return step with an
 * abrupt PromiseResolve — the request rejects with the reason instead
 * of the .return() caller seeing a throw. Get(v, "constructor") under
 * absorb is reported in *isAbrupt; normal completion returns a native
 * promise (SameValue ride, or the capability lane). */
MValue m_promise_resolve_value_capture(VM* vm, MValue v, int* isAbrupt) {
    *isAbrupt = 0;
    if (!m_is_promise(v) && !spec_is_object(v)) {
        /* the primitive lane, capture twin: mint + settle (see
         * m_promise_resolve_value) */
        MPromise* p = m_promise_new();
        m_promise_settle(vm, p, 1, v);
        return m_promise_value(p);
    }
    int athrew = 0;
    MValue ctor = read_prop_absorbing(vm, v, "constructor", &athrew);
    if (athrew) { *isAbrupt = 1; return ctor; }
    MValue defCtor = m_vm_global_at(vm, host_global_index("Promise"));
    if (ctor == defCtor)
        return v; /* SameValue(x.constructor, C) — rides */
    if (!m_is_promise(v)) {
        /* the object lane, inlined (see m_promise_resolve_value) */
        MPromise* p = m_promise_new();
        int gthrew = 0;
        MValue tv = m_call_absorbing(vm,
            m_fn_value(m_native_fn_at(vm,
                m_registry_offset(MREG_PROMISE_INTERNAL, 5))),
            v, &gthrew);
        if (gthrew) {
            m_promise_settle(vm, p, 2, tv);
        } else if (m_is_fn(tv)) {
            m_promise_thenable_job(vm, p, tv, v);
        } else {
            m_promise_settle(vm, p, 1, v);
        }
        return m_promise_value(p);
    }
    MPromiseCap cap;
    MValue fail;
    if (!promise_capability(vm, defCtor, &cap, &fail)) {
        *isAbrupt = 1;
        return fail;
    }
    int threw = 0;
    MValue out = m_call_absorbing(vm, cap.resolve, v, &threw);
    if (threw) { *isAbrupt = 1; return out; }
    return cap.promise;
}

/* — the plain-shape protector (the species read law's fast lane) —
 *
 * The read law native_promise_then runs before minting its result
 * (Get constructor, Get @@species, IsConstructor the value) is
 * observable only through user code: an own getter on the receiver,
 * a replaced intrinsic slot, a swapped prototype. When the receiver
 * is a plain engine promise whose whole reading path is provably the
 * intrinsic one — pointer identity, re-proved per call, no
 * invalidation wiring to keep honest — the law resolves to the
 * planted answers without one user-visible step: constructor is the
 * intrinsic %Promise% ctor, its @@species is the planted getter-only
 * accessor, and the accessor returns `this`. The lane then takes the
 * default fast mint, the law's own outcome for this shape. A poisoned
 * or merely non-intrinsic shape falls back to the full read law —
 * byte-true either way; the protector only skips steps whose
 * observables are already in hand (the shape node's validity cells
 * memoize; mikro re-proves). */
static int promise_species_plain(VM* vm, MPromise* p) {
    if (p->named != NULL || p->proto != NULL) return 0;
    if (!sPlainReady) { /* first use: boot is done, the shapes exist */
        MFn* ctorN = m_native_fn_at(
            vm, m_registry_offset(MREG_PROMISE_CTOR, 0));
        FnProp* fp = ctorN ? fnprops_find(ctorN) : NULL;
        sPlainPromiseProto = fp ? fp->proto : NULL;
        sPlainCtorKey = m_string_ascii("constructor");
        sPlainReady = 1;
        if (!sPlainPromiseProto) return 0;
    }
    /* Promise.prototype.constructor still the intrinsic %Promise% */
    MValue* slot = m_object_find(sPlainPromiseProto,
                                 m_ptr_value(sPlainCtorKey));
    if (!slot) return 0;
    MFn* ctorN = m_native_fn_at(
        vm, m_registry_offset(MREG_PROMISE_CTOR, 0));
    if (!m_is_fn(*slot) || m_as_fn(*slot) != ctorN) return 0;
    /* @@species on the ctor still the planted getter-only accessor */
    MValue sk = sym_boot_symbol(vm, "species");
    if (sk == M_UNDEFINED) return 0;
    FnProp* fp = fnprops_find(ctorN);
    if (!fp || !fp->props) return 0;
    MAccessor* acc = m_object_find_accessor(fp->props, sk);
    if (!acc || acc->set != M_UNDEFINED || !m_is_fn(acc->get))
        return 0;
    return m_as_fn(acc->get) == m_native_fn_at(
        vm, m_registry_offset(MREG_PROMISE_SPECIES, 0));
}

static MValue native_promise_then(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_promise(thisv))
        m_throw_named(vm, "TypeError",
                      "Method Promise.prototype.then called on incompatible receiver");
    /* spec 27.5.3.3 step 3-4: SpeciesConstructor(promise, %Promise%).
     * the read law runs fully — Get(constructor) under absorb (a
     * poisoned getter propagates out of then), the non-object refusal
     * (node's exact text), Get(C, @@species) (a throwing getter
     * propagates raw), the IsConstructor gate on a present S (node's
     * exact text). The construct law: NewPromiseCapability(S)
     * runs Construct(S, «GetCapabilitiesExecutor») and its result is the
     * capability promise, whatever it is (the arbitrary-object law);
     * derived-subclass promises still mint plain (the species
     * keep ruling — subclass mints stay out-of-profile);
     * only the default %Promise% lane keeps the engine's fast mint */
    MValue ctorForCap = M_UNDEFINED; /* a present, IsConstructor'd S */
    if (!promise_species_plain(vm, m_as_promise(thisv))) {
        /* the full read law — the receiver shape is (or might be)
         * user-visible: poisoned getters, replaced intrinsics, a
         * swapped prototype. Runs exactly as before, observables
         * and all. */
        int threw = 0;
        MValue ctor = read_prop_absorbing(vm, thisv, "constructor",
                                          &threw);
        if (threw) m_throw(vm, ctor);
        if (ctor != M_UNDEFINED) {
            if (!spec_is_object(ctor))
                m_throw_named(vm, "TypeError",
                              "The .constructor property is not an object");
            {
                MValue sk = sym_boot_symbol(vm, "species");
                if (sk != M_UNDEFINED) {
                    MValue S = get_prop_key(vm, ctor, sk);
                    if (S != M_UNDEFINED && S != M_NULL) {
                        if (!m_is_constructor(vm, S))
                            m_throw_named(vm, "TypeError",
                                "object.constructor[Symbol.species] is not a constructor");
                        /* S steers the capability mint */
                        ctorForCap = S;
                    }
                }
            }
        }
    } /* else: the plain-shape protector proved the whole read law is
       * the planted default — species resolves to the intrinsic
       * %Promise%, which is the default fast mint's shape; the read
       * law's user-visible steps never fire (nothing user-written sits
       * on the path it proved clean) */
    MPromise* p = m_as_promise(thisv);
    m_promise_mark_handled(vm, p);
    MReaction* r = gc_alloc(GC_REACTION, sizeof *r);
    r->next = NULL;
    reaction_flavor_zero(r); /* zero first — flavor_zero owns these slots
                                 (it clears capResolve/capReject/customCap),
                                 so it must run before the lanes assign them;
                                 the pre-fix order ran it after and wiped the
                                 species/custom-capability lane — the then()
                                 settle then took the raw m_promise_settle
                                 shortcut on a capability promise that isn't
                                 an MPromise (a derived ctor returning a
                                 non-promise object) and smashed its memory */
    r->onF = (argc >= 1 && m_is_fn(args[0])) ? args[0] : M_UNDEFINED;
    r->onR = (argc >= 2 && m_is_fn(args[1])) ? args[1] : M_UNDEFINED;
    if (ctorForCap != M_UNDEFINED) {
        /* NewPromiseCapability(S) — Construct(S, «executor»)
         * runs the user ctor synchronously; abrupt propagates out of
         * then (its throw is the observable, node-true); the returned
         * value (an arbitrary object is legal there) is the capability
         * promise, and the reaction settles through the pair */
        MPromiseCap cap;
        MValue fail;
        if (!promise_capability(vm, ctorForCap, &cap, &fail))
            m_throw(vm, fail);
        r->target = cap.promise;
        r->capResolve = cap.resolve;
        r->capReject = cap.reject;
        r->customCap = 1;
    } else {
        r->target = m_promise_value(m_promise_new());
    }
    r->index = 0;
    r->passthrough = 0;
    r->internal = 0;
    r->suspend = NULL;
    MValue target = r->target; /* capture before the queue path frees r */
    if (p->state != 0) {
        promise_enqueue(p, r); /* settled: a FIFO job at the next drain */
    } else {
        promise_append_reaction(p, r);
    }
    return target;
}

MValue m_promise_then_internal(VM* vm, MValue promise, MValue onF, MValue onR) {
    MPromise* p = m_as_promise(promise);
    m_promise_mark_handled(vm, p);
    MReaction* r = gc_alloc(GC_REACTION, sizeof *r);
    r->next = NULL;
    r->onF = onF;
    r->onR = onR;
    r->target = m_promise_value(m_promise_new());
    r->index = 0;
    r->passthrough = 0;
    r->internal = 0;
    r->suspend = NULL;
    reaction_flavor_zero(r);
    MValue target = r->target;
    if (p->state != 0) {
        promise_enqueue(p, r);
    } else {
        promise_append_reaction(p, r);
    }
    return target;
}

static MValue native_promise_catch(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* spec sec-promise.prototype.catch: Get(then) → Invoke — no receiver
     * check beyond object-coercibility (a plain object falls straight
     * to the Invoke TypeError; node pins the texts) */
    MValue promise = thisv;
    /* spec Invoke(promise, "then", …): the Get rides ToObject — only
     * undefined/null refuse (node's own Get-error texts); primitives
     * box and answer on their prototype's patched .then */
    if (promise == M_UNDEFINED)
        m_throw_named(vm, "TypeError",
                      "Cannot read properties of undefined (reading 'then')");
    if (promise == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot read properties of null (reading 'then')");
    MValue getRecv = spec_is_object(promise) ? promise
                                             : m_box_primitive(vm, promise);
    int threw = 0;
    MValue onR = argc >= 1 ? args[0] : M_UNDEFINED;
    MValue then = read_prop_absorbing(vm, getRecv, "then", &threw);
    if (threw) m_throw(vm, then); /* spec: abrupt propagates out of catch */
    if (!m_is_fn(then))
        m_throw_named(vm, "TypeError", "undefined is not a function");
    /* the intrinsic-then direct lane: the read 'then' pointer-identical
     * to %Promise%.prototype.then on a promise receiver — Invoke's
     * contract here is exactly native_promise_then's body on this
     * receiver; call it without the absorbing boundary. Any other
     * then (user-replaced, inherited exotic) rides the public Invoke,
     * observables and all. */
    if (m_is_promise(promise) && m_as_fn(then) == m_native_fn_at(
            vm, m_registry_offset(MREG_PROMISE_METHODS, 0))) {
        MValue cargs[2] = { M_UNDEFINED, onR };
        return native_promise_then(vm, promise, cargs, 2);
    }
    int threw2 = 0;
    MValue rp2 = m_call_absorbing_this2(vm, then, promise, M_UNDEFINED,
                                         onR, &threw2);
    if (threw2) m_throw(vm, rp2); /* spec: abrupt propagates out of catch */
    return rp2;
}

static MValue native_promise_finally(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* spec sec-promise.prototype.finally: Type(promise) must be Object;
     * the observed .then comes from the receiver itself (monkey-patched
     * .then routes through here — the finally-observability rows). The
     * result capability is minted against %Promise% (the Species
     * machinery is out of profile — deviation index). */
    MValue promise = thisv;
    if (!spec_is_object(promise))
        m_throw_named(vm, "TypeError",
                      "Promise.prototype.finally called on non-object");
    MValue onFinally = argc >= 1 ? args[0] : M_UNDEFINED;
    /* spec sec-promise.prototype.finally step 2-3: SpeciesConstructor(promise,
     * %Promise%) runs before the then read — a poisoned constructor/species
     * getter on the receiver propagates out of finally (node-probed:
     * get-order [ctor, then]); the non-object refusal and the IsConstructor
     * gate on present S are node's exact texts. The minted capability stays
     * the engine's default mint (the frozen SpeciesConstructor machinery
     * is out of profile — deviation index) — this read law is observable
     * side-effect only */
    {
        /* spec sec-promise.prototype.finally step 2-3: SpeciesConstructor(
         * promise, %Promise%) before the then read — the plain-shape
         * protector carries the whole law here (same node-true
         * observables: a poisoned shape falls to the absorbing reads
         * below, byte-for-byte), so the default-promise case never
         * pays the gadget reads */
        if (!(m_is_promise(thisv) &&
              promise_species_plain(vm, m_as_promise(thisv)))) {
            int threw4 = 0;
            MValue ctor = read_prop_absorbing(vm, promise, "constructor",
                                              &threw4);
            if (threw4) m_throw(vm, ctor);
            if (ctor != M_UNDEFINED) {
                if (!spec_is_object(ctor))
                    m_throw_named(vm, "TypeError",
                                  "The .constructor property is not an object");
                {
                    MValue sk = sym_boot_symbol(vm, "species");
                    if (sk != M_UNDEFINED) {
                        MValue S = get_prop_key(vm, ctor, sk);
                        if (S != M_UNDEFINED && S != M_NULL &&
                            !m_is_constructor(vm, S))
                            m_throw_named(vm, "TypeError",
                                "object.constructor[Symbol.species] is not a constructor");
                    }
                }
            }
        }
    }
    int threw = 0;
    MValue then = read_prop_absorbing(vm, promise, "then", &threw);
    if (threw) m_throw(vm, then); /* spec: abrupt propagates out of finally */
    if (!m_is_fn(then))
        m_throw_named(vm, "TypeError", "undefined is not a function");
    if (!m_is_fn(onFinally)) {
        /* spec sec-promise.prototype.finally, non-callable onFinally:
         * thenFinally = catchFinally = onFinally (raw — undefined included),
         * and the result is the Invoke call's result, untransformed —
         * no capability is minted at all (node-probed: finally(1) on a
         * monkey-patched then calls then(1, 1) and returns its result) */
        int threw3 = 0;
        MValue rp3;
        if (m_is_promise(promise) && m_as_fn(then) == m_native_fn_at(
                vm, m_registry_offset(MREG_PROMISE_METHODS, 0))) {
            /* the intrinsic-then direct lane (see catch) */
            MValue fargs[2] = { onFinally, onFinally };
            rp3 = native_promise_then(vm, promise, fargs, 2);
        } else {
            rp3 = m_call_absorbing_this2(vm, then, promise,
                                         onFinally, onFinally, &threw3);
        }
        if (threw3) m_throw(vm, rp3);
        if (m_is_promise(rp3)) m_promise_mark_handled(vm, m_as_promise(rp3));
        return rp3;
    }
    /* the returned result capability (spec step: NewPromiseCapability(C)).
     * The finally lane's result is ALWAYS an engine promise (the
     * capability ctor is the %Promise% intrinsic), and the box consumers
     * — the finarm paths, the element arm's kind 5/6/7, the recover
     * hops — settle box.promise directly through mb_defer_settle /
     * m_promise_settle whenever it IS a promise (their resolver reads
     * are the user-ctor fallbacks, dead in this lane). So the box mints
     * lean: {promise} only — no resolver pair, no AlreadyResolved
     * record, no binds. The finarm's threw/fail fallbacks carry the
     * same guarantee through their own promise guards (below). */
    MPromise* mp = m_promise_new();
    MValue mPromise = m_promise_value(mp);
    MObject* mbBox = m_object_new();
    m_obj_set_key(mbBox, "promise", mPromise);
    /* (the valueThunk/thrower boxes are minted by the finarm per
     * outcome — only the arm boxes are needed here) */
    /* arm boxes */
    MObject* fbox = m_object_new();
    m_obj_set_key(fbox, "onFinally", onFinally);
    m_obj_set_key(fbox, "rev", m_number_value(0));
    m_obj_set_key(fbox, "cap", m_obj_value(mbBox));
    MObject* rbox = m_object_new();
    m_obj_set_key(rbox, "onFinally", onFinally);
    m_obj_set_key(rbox, "rev", m_number_value(1));
    m_obj_set_key(rbox, "cap", m_obj_value(mbBox));
    MValue finarm = m_fn_value(m_native_fn_at(vm,
        m_registry_offset(MREG_PROMISE_INTERNAL, 8)));
    MValue afF = m_promise_bind_this(vm, finarm, m_obj_value(fbox));
    MValue afR = m_promise_bind_this(vm, finarm, m_obj_value(rbox));
    int threw2 = 0;
    MValue rp2;
    if (m_is_promise(promise) && m_as_fn(then) == m_native_fn_at(
            vm, m_registry_offset(MREG_PROMISE_METHODS, 0))) {
        /* the intrinsic-then direct lane (see catch): the arms ride the
         * intrinsic then as two ordinary handlers, byte-identical to
         * Invoke's contract */
        MValue fargs[2] = { afF, afR };
        rp2 = native_promise_then(vm, promise, fargs, 2);
    } else {
        rp2 = m_call_absorbing_this2(vm, then, promise, afF, afR,
                                     &threw2);
    }
    if (threw2) m_throw(vm, rp2); /* spec: abrupt propagates out of finally */
    if (m_is_promise(rp2)) m_promise_mark_handled(vm, m_as_promise(rp2));
    return mPromise;
}

/* the executor's resolver pair. The ctor binds the
 * promise as the pair's first spliced argument, so a resolver always
 * knows which promise it settles. The old design read a VM register,
 * so any resolver called outside that window (the single most common
 * Promise idiom, `new Promise((r) => setTimeout(r, N))`, and every
 * deferred-reject) resolved nothing: no settle, no reactions, no
 * unhandled report — silent. */
static MValue native_promise_resolve_fn(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* the shared [[AlreadyResolved]] record — checked before everything;
     * the first call latches it (even a malformed call latches) */
    if (m_is_obj(thisv)) {
        MObject* rec = m_as_obj(thisv);
        if (m_obj_get_num(rec, "called") != 0.0)
            return M_UNDEFINED;
        m_obj_set_key(rec, "called", m_number_value(1));
    }
    if (argc < 1 || !m_is_promise(args[0])) return M_UNDEFINED;
    MPromise* p = m_as_promise(args[0]);
    if (p->state != 0) return M_UNDEFINED; /* settled already: ignored */
    if (argc < 2) {
        m_promise_settle(vm, p, 1, M_UNDEFINED);
        return M_UNDEFINED;
    }
    MValue v = args[1];
    if (m_is_promise(v) && m_as_promise(v) == p) {
        /* spec 27.2.4.3.2 Promise Resolve Functions step 1:
         * SameValue(resolution, promise) — reject with TypeError
         * (the self-cycle rows) */
        m_promise_settle(vm, p, 2,
            m_error_value(vm, "TypeError",
                "Chaining cycle detected for promise #<Promise>"));
        return M_UNDEFINED;
    }
    /* spec 27.2.4.3.2 Promise Resolve Functions step 8-12: the Get
     * of "then" happens for every object resolution — a promise
     * instance whose own/proto `then` was overridden fires it (node
     * probed: reads at resolve-time = 1 for a poisoned getter on a
     * promise). The generic arm is the spec arm:
     * Get under absorb (a throwing getter rejects with it), a
     * callable then queues one PromiseResolveThenableJob, anything
     * else fulfills with v. The builtin reaction path then rides the
     * ordinary two-hop chain, same interleave as node
     * (promise_adopt stays for the internal combinator/finally
     * chains, which pass engine-known promises) */
    if (spec_is_object(v)) {
        int gthrew = 0;
        MValue tv = m_call_absorbing(vm,
            m_fn_value(m_native_fn_at(vm,
                m_registry_offset(MREG_PROMISE_INTERNAL, 5))),
            v, &gthrew);
        if (gthrew) { m_promise_settle(vm, p, 2, tv); return M_UNDEFINED; }
        if (m_is_fn(tv)) { m_promise_thenable_job(vm, p, tv, v); return M_UNDEFINED; }
    }
    m_promise_settle(vm, p, 1, v);
    return M_UNDEFINED;
}

static MValue native_promise_reject_fn(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (m_is_obj(thisv)) {
        MObject* rec = m_as_obj(thisv);
        if (m_obj_get_num(rec, "called") != 0.0)
            return M_UNDEFINED;
        m_obj_set_key(rec, "called", m_number_value(1));
    }
    if (argc < 1 || !m_is_promise(args[0])) return M_UNDEFINED;
    MPromise* p = m_as_promise(args[0]);
    if (p->state != 0) return M_UNDEFINED;
    m_promise_settle(vm, p, 2, argc >= 2 ? args[1] : M_UNDEFINED);
    return M_UNDEFINED;
}

/* — spec NewPromiseCapability (the promise-capability tier) —
 * Exactly one capability is in flight in a vm at a time (the Construct
 * happens synchronously); the executor records the constructed
 * promise's (resolve, reject) pair. A user ctor that stashes the
 * executor and calls it later finds sCapInflight spent — the second
 * call throws TypeError, the spec's already-resolved guard
 * (capability-executor-called-twice). The box never escapes to
 * userland: promise/resolve/reject are read back into C locals at
 * Construct return. */
MObject* sCapInflight = NULL;

/* mikro's tags are not the spec's is-object: Type(v) is "Object" for
 * any object operand — ordinary objects, arrays, maps/sets/weak
 * containers, buffers, typed arrays, dates, promises, hashes/ciphers,
 * and functions (callable objects). The spec Type checks on receivers
 * and constructors mean this union, not m_is_obj alone. */
MObject* m_special_proto_override(MValue v) {
    switch (v & M_TOP_MASK) {
        case M_TAG_PROMISE:
            return m_as_promise(v)->proto;
        case M_TAG_SET:
            return m_as_set(v)->proto;
        case M_TAG_MAP:
            return m_as_map(v)->proto;
        case M_TAG_ARRAYBUFFER:
            return m_as_arraybuffer(v)->proto;
        case M_TAG_DATAVIEW:
            return m_as_dataview(v)->proto;
        case M_TAG_TYPEDARRAY:
            return m_as_typedarray(v)->proto;
        default:
            return NULL;
    }
}
void m_special_set_proto(MValue v, MObject* p) {
    switch (v & M_TOP_MASK) {
        case M_TAG_PROMISE:
            m_as_promise(v)->proto = p;
            break;
        case M_TAG_SET:
            m_as_set(v)->proto = p;
            break;
        case M_TAG_MAP:
            m_as_map(v)->proto = p;
            break;
        case M_TAG_ARRAYBUFFER:
            m_as_arraybuffer(v)->proto = p;
            break;
        case M_TAG_DATAVIEW:
            m_as_dataview(v)->proto = p;
            break;
        case M_TAG_TYPEDARRAY:
            m_as_typedarray(v)->proto = p;
            break;
        default:
            break;
    }
}

int spec_is_object(MValue v) {
    switch (v & M_TOP_MASK) {
        case M_TAG_OBJ:
        case M_TAG_ARR:
        case M_TAG_MAP:
        case M_TAG_BUFFER:
        case M_TAG_ARRAYBUFFER:
        case M_TAG_DATAVIEW:
        case M_TAG_TYPEDARRAY:
        case M_TAG_DATE:
        case M_TAG_PROMISE:
        case M_TAG_HASH:
        case M_TAG_CIPHER:
        case M_TAG_SET:
        case M_TAG_FN:
            return 1;
        default:
            return 0;
    }
}

/* OrdinaryHasProperty for a string key, no accessors fired — walks the
 * kind chain (objects, fns, arrays, promise faces, view named layers)
 * for an own data/accessor record. The 'cause' presence check in
 * InstallErrorCause (spec ES2022) — HasProperty sees own and inherited
 * (proto-chain) records without running a getter; the Get fires right
 * after, per spec order */
int value_has_string_prop(VM* vm, MValue obj, MValue key) {
    int pd = 0;
    for (MValue cur = obj; cur != M_NULL && cur != M_UNDEFINED && pd < 64;
         pd++, cur = m_next_proto_value(vm, cur)) {
        if (m_is_obj(cur)) {
            MObject* p = m_as_obj(cur);
            if (m_object_find(p, key) || m_object_find_accessor(p, key))
                return 1;
            continue;
        }
        if (m_is_fn(cur)) {
            FnProp* q = fnprops_find(m_as_fn(cur));
            if (q && q->props &&
                (m_object_find(q->props, key) ||
                 m_object_find_accessor(q->props, key)))
                return 1;
            continue;
        }
        if (m_is_arr(cur)) {
            MArray* a = m_as_arr(cur);
            if (a->named &&
                (m_object_find(a->named, key) ||
                 m_object_find_accessor(a->named, key)))
                return 1;
            continue;
        }
        if (m_is_promise(cur) || m_is_typedarray(cur) ||
            m_is_arraybuffer(cur) || m_is_dataview(cur)) {
            MObject* nm = m_is_promise(cur) ? m_as_promise(cur)->named
                : m_is_typedarray(cur) ? m_as_typedarray(cur)->named
                : m_is_arraybuffer(cur) ? m_as_arraybuffer(cur)->named
                : m_as_dataview(cur)->named;
            if (nm && (m_object_find(nm, key) ||
                       m_object_find_accessor(nm, key)))
                return 1;
            continue;
        }
        /* a primitive hop cannot exist inside an object chain */
    }
    return 0;
}

static MValue m_obj_get_key(MObject* o, const char* key) {
    MValue k = m_ptr_value(m_key_ascii(key));
    return m_object_get(o, k);
}

static void m_obj_set_key(MObject* o, const char* key, MValue v) {
    MValue k = m_ptr_value(m_key_ascii(key));
    m_object_set(o, k, v);
}

static double m_obj_get_num(MObject* o, const char* key) {
    MValue v = m_obj_get_key(o, key);
    return m_is_number(v) ? m_as_double(v) : 0;
}

static MObject* m_obj_get_obj(MObject* o, const char* key) {
    MValue v = m_obj_get_key(o, key);
    return m_is_obj(v) ? m_as_obj(v) : NULL;
}

MValue m_promise_bind_this(VM* vm, MValue handler, MValue thisv) {
    MValue a[1] = { thisv };
    return m_fn_bind(vm, handler, a, 1);
}

/* readkey absorbing helper: runs the Invoke/Get-part reads under the
 * capability machinery (constructor poisoning, then poisoning, done/
 * value getter poisoning — anything that can throw) */
static MValue native_promise_read_key(VM* vm, MValue thisv,
                                      MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 2)
        return M_UNDEFINED;
    /* the spec GetMethod law: Get on undefined/null yields undefined
     * instead of an abrupt (the refusal machinery owns the message) */
    if (args[0] == M_UNDEFINED || args[0] == M_NULL)
        return M_UNDEFINED;
    if (m_is_sym(args[1])) return get_prop_key(vm, args[0], args[1]);
    if (m_is_string(args[1]))
        return m_vm_get_prop(vm, args[0],
                             m_str_utf8dup(m_as_string(args[1])));
    return M_UNDEFINED;
}

/* the NewPromiseCapability executor: records whatever the ctor passes
 * (even non-callables — the Callability checks run after Construct) */
static MValue native_promise_capability_executor(VM* vm, MValue thisv,
                                                 MValue* args,
                                                 uint32_t argc) {
    (void)thisv;
    MObject* cap = sCapInflight;
    if (!cap)
        m_throw_named(vm, "TypeError",
                      "Promise executor has already been invoked with "
                      "non-undefined arguments");
    /* spec NewPromiseCapability's executor closure: the checks run on
     * the record's slots, not on call count — a first executor() call
     * with both args undefined is legal and the record stays
     * {undefined, undefined} */
    MValue curR = m_obj_get_key(cap, "resolve");
    MValue curJ = m_obj_get_key(cap, "reject");
    if (curR != M_UNDEFINED || curJ != M_UNDEFINED)
        m_throw_named(vm, "TypeError",
                      "Promise executor has already been invoked with "
                      "non-undefined arguments");
    m_obj_set_key(cap, "resolve", argc >= 1 ? args[0] : M_UNDEFINED);
    m_obj_set_key(cap, "reject", argc >= 2 ? args[1] : M_UNDEFINED);
    return M_UNDEFINED;
}

/* spec NewPromiseCapability(C): IsConstructor(C) → Construct(C,
 * executor) → the executor records the pair → IsCallable checks. Any
 * abrupt lands in *fail for the caller to route (spec propagates it
 * out of the enclosing algorithm). Returns 1 on success. */
static int promise_capability(VM* vm, MValue C, MPromiseCap* out,
                              MValue* fail) {
    *fail = M_UNDEFINED;
    if (!m_is_constructor(vm, C)) {
        MString* shown = m_value_string(C);
        char buf[240];
        snprintf(buf, sizeof buf, "%s is not a constructor",
                 m_str_utf8dup(shown));
        *fail = m_error_value(vm, "TypeError", buf);
        return 0;
    }
    /* the intrinsic lane. When C is the %Promise% constructor itself,
     * NewPromiseCapability constructs the default ctor with the
     * GetCapabilitiesExecutor — the constructed object is the plain
     * engine promise and the resolve/reject pair native_promise_ctor
     * hands the executor is exactly m_promise_resolvers' pair. The
     * generic road (capability box + sCapInflight + executor record +
     * binds, all per call) is what every default then/catch/finally
     * rode after the species accessor landed (@@species returns `this`,
     * so S is the constructor itself and never undefined) — the await
     * profile spent its top block minting capabilities that are
     * byte-for-byte this fast lane's result. Nothing the generic road
     * does is user-observable here: the executor record's only
     * consumer is the intrinsic ctor, and no user code runs inside
     * the Construct. */
    {
        MValue intrinsicCtor = m_fn_value(m_native_fn_at(
            vm, m_registry_offset(MREG_PROMISE_CTOR, 0)));
        if (m_is_fn(C) && m_as_fn(C) == m_as_fn(intrinsicCtor)) {
            MPromise* p = m_promise_new();
            MValue res, rej;
            m_promise_resolvers(vm, p, &res, &rej);
            MObject* cap = m_object_new();
            m_obj_set_key(cap, "resolve", res);
            m_obj_set_key(cap, "reject", rej);
            m_obj_set_key(cap, "promise", m_promise_value(p));
            out->box = cap;
            out->promise = m_promise_value(p);
            out->resolve = res;
            out->reject = rej;
            return 1;
        }
    }
    MObject* cap = m_object_new();
    m_obj_set_key(cap, "resolve", M_UNDEFINED);
    m_obj_set_key(cap, "reject", M_UNDEFINED);
    MValue executor =
        m_fn_value(m_native_fn_at(vm, m_registry_offset(MREG_PROMISE_INTERNAL, 9)));
    MObject* saved = sCapInflight;
    sCapInflight = cap;
    int threw = 0;
    MValue promise = m_construct_absorbing(vm, C, &executor, 1, &threw);
    sCapInflight = saved;
    if (threw) {
        *fail = promise;
        return 0;
    }
    MValue res = m_obj_get_key(cap, "resolve");
    MValue rej = m_obj_get_key(cap, "reject");
    if (!m_is_fn(res) || !m_is_fn(rej)) {
        *fail = m_error_value(vm, "TypeError",
                              "Promise resolve or reject function is not callable");
        return 0;
    }
    m_obj_set_key(cap, "promise", promise);
    out->box = cap;
    out->promise = promise;
    out->resolve = res;
    out->reject = rej;
    return 1;
}

/* absorbing typed-Get: `obj[key]` with exceptions routed to *threw */
MValue read_prop_absorbing(VM* vm, MValue obj, const char* key,
                                  int* threw) {
    MValue mid = m_ptr_value(m_key_ascii(key));
    return m_call_absorbing2(vm,
        m_fn_value(m_native_fn_at(vm,
            m_registry_offset(MREG_PROMISE_INTERNAL, 10))),
        obj, mid, threw);
}

/* PromiseResolve(C, x) — spec sec-promise-resolve; the returned
 * capability-promise lands in *out; abrupt -> *fail */
static int promise_resolve(VM* vm, MValue C, MValue x, MValue* out,
                           MValue* fail) {
    *fail = M_UNDEFINED;
    if (m_is_promise(x)) {
        /* IsPromise(x) → Get(x, "constructor") — poisoning throws */
        int threw = 0;
        MValue ctor = read_prop_absorbing(vm, x, "constructor", &threw);
        if (threw) {
            *fail = ctor;
            return 0;
        }
        if (m_is_fn(ctor) && m_is_fn(C) &&
            m_as_fn(ctor) == m_as_fn(C)) {
            *out = x;
            return 1;
        }
        if (C == ctor) {
            *out = x;
            return 1;
        }
        MPromiseCap cap;
        if (!promise_capability(vm, C, &cap, fail))
            return 0;
        int threw2 = 0;
        MValue r = m_call_absorbing(vm, cap.resolve, x, &threw2);
        if (threw2) {
            *fail = r;
            return 0;
        }
        *out = cap.promise;
        return 1;
    }
    MPromiseCap cap;
    if (!promise_capability(vm, C, &cap, fail))
        return 0;
    int threw2 = 0;
    MValue r = m_call_absorbing(vm, cap.resolve, x, &threw2);
    if (threw2) {
        *fail = r;
        return 0;
    }
    *out = cap.promise;
    return 1;
}

/* the final Call(cap.resolve, undefined, « v ») with the
 * reject-fallback the spec mandates (capability-resolve-throws-reject):
 * the thrown reason rejects the capability instead of dangling it */
static void cap_settle(VM* vm, MValue capResolve, MValue capReject,
                       MValue v) {
    int threw = 0;
    MValue r = m_call_absorbing(vm, capResolve, v, &threw);
    if (threw) {
        int threw2 = 0;
        (void)m_call_absorbing(vm, capReject, r, &threw2);
    }
}

static void cap_reject_swallow(VM* vm, MValue capReject, MValue v) {
    int threw = 0;
    (void)m_call_absorbing(vm, capReject, v, &threw);
}

/* the element arm (registry "elmarm"): bound this carries the box
 * {kind 1 all · 2 race · 3 any · 4 allSettled, rev 0|1, index, cap}.
 * Spec: the element resolving functions record at [[Index]] and settle
 * the result capability at zero remaining; the capability's resolve
 * function is AlreadyResolved-guarded internally so late outcomes
 * after a first win no-op without a latch. */
static MValue native_promise_element_arm(VM* vm, MValue thisv,
                                         MValue* args, uint32_t argc) {
    MObject* el = m_is_obj(thisv) ? m_as_obj(thisv) : NULL;
    if (!el) return M_UNDEFINED;
    int kind = (int)m_obj_get_num(el, "kind");
    int rev  = (int)m_obj_get_num(el, "rev");
    uint32_t index = (uint32_t)m_obj_get_num(el, "index");
    MObject* cap = m_obj_get_obj(el, "cap");
    if (!cap) return M_UNDEFINED;
    /* the spec resolveElement [[AlreadyResolved]] flag — shared between
     * an element's resolve and reject functions: the first call wins,
     * every later call (of either arm) is a no-op */
    {
        MValue seenV = m_obj_get_key(el, "seen");
        if (m_is_obj(seenV)) {
            MObject* seen = m_as_obj(seenV);
            if (m_obj_get_num(seen, "acted") != 0.0)
                return M_UNDEFINED;
            m_obj_set_key(seen, "acted", m_number_value(1));
        }
    }
    MValue v = argc >= 1 ? args[0] : M_UNDEFINED;
    /* the capture-kinds: the promise result capability's valueThunk /
     * thrower closures forward the original outcome (the spec Clo
     * captures F.[[Value]] / F.[[Reason]]), never the argument */
    if (kind == 5 || kind == 6) {
        MValue stored = m_obj_get_key(el, "stored");
        MValue capRes = m_obj_get_key(cap, "resolve");
        MValue mbP = m_obj_get_key(cap, "promise");
        if (m_is_promise(mbP)) {
            mb_defer_settle(vm, mbP, (uint8_t)(kind == 5 ? 1 : 2), stored);
            return M_UNDEFINED;
        }
        if (kind == 5) cap_settle(vm, capRes, m_obj_get_key(cap, "reject"), stored);
        else cap_reject_swallow(vm, m_obj_get_key(cap, "reject"), stored);
        return M_UNDEFINED;
    }
    if (kind == 7) { /* finally's thrower: reject mbCap with the argument, one hop later */
        MValue mbP = m_obj_get_key(cap, "promise");
        if (m_is_promise(mbP)) {
            mb_defer_settle(vm, mbP, 2, v);
            return M_UNDEFINED;
        }
        cap_reject_swallow(vm, m_obj_get_key(cap, "reject"), v);
        return M_UNDEFINED;
    }
    MValue capResolve = m_obj_get_key(cap, "resolve");
    MValue capReject = m_obj_get_key(cap, "reject");
    /* results is an MArray — arrays are not m_is_obj; look the raw
     * value up instead of the object gate */
    /* race never mints element boxes — the capability's own resolve/
     * reject travel straight to then (see the bootstrap's mode-2 arm) */
    /* all's onRejected is the capability's raw reject — the arm is
     * never minted (see the bootstrap's mode-1 arm) */
    /* any's onFulfilled is the capability's raw resolve — the arm is
     * never minted (see the bootstrap's mode-3 arm) */
    /* record the outcome at the element's own index (any reject / all
     * fulfill / allSettled both arms) */
    {
        MArray* results = NULL;
        MValue rv = m_object_get(cap, m_ptr_value(m_key_ascii("results")));
        if (m_is_arr(rv)) results = m_as_arr(rv);
        if (results) {
            if (kind == 4) {
                MObject* rec = m_object_new();
                m_obj_set_key(rec, "status",
                              m_ptr_value(m_string_new(rev == 0 ? "fulfilled"
                                                                : "rejected",
                                                       rev == 0 ? 9 : 8)));
                m_obj_set_key(rec, rev == 0 ? "value" : "reason", v);
                m_array_set(results, index, m_obj_value(rec));
            } else {
                m_array_set(results, index, v);
            }
        }
    }
    /* decrement; at zero the accumulation resolves the capability */
    double remaining = m_obj_get_num(cap, "remaining") - 1;
    m_obj_set_key(cap, "remaining", m_number_value(remaining));
    if (remaining > 0) return M_UNDEFINED;
    if (kind == 3) {
        /* any: all rejected — AggregateError("All promises were
         * rejected", errors) with index-ordered errors */
        MValue agg = m_error_value(vm, "AggregateError",
                                   "All promises were rejected");
        MValue errKey = m_ptr_value(m_key_ascii("errors"));
        MValue rsv = m_object_get(cap, m_ptr_value(m_key_ascii("results")));
        m_object_set(m_as_obj(agg), errKey, rsv);
        m_object_set_attrs(m_as_obj(agg), errKey,
                           MP_WRITABLE | MP_CONFIGURABLE);
        cap_reject_swallow(vm, capReject, agg);
        return M_UNDEFINED;
    }
    /* all / allSettled: capability resolves with the values array */
    MValue rsv = m_object_get(cap, m_ptr_value(m_key_ascii("results")));
    cap_settle(vm, capResolve, capReject, rsv);
    return M_UNDEFINED;
}

/* resolve/reject the mb-capability through one adoption hop — the
 * deferral node's finally chain carries (its valueThunk goes through
 * PerformPromiseThen before the result settles), so interleavings
 * with sibling chains stay byte-identical (the pinned async law) */
static void mb_defer_settle(VM* vm, MValue mbPromiseValue, uint8_t state,
                            MValue v) {
    if (!m_is_promise(mbPromiseValue)) {
        /* userland capability promise: settle inline through the
         * recorded resolver — never internal, no hop tax */
        return; /* caller falls back to the direct call */
    }
    MPromise* wrap = m_promise_new();
    m_promise_adopt(vm, m_as_promise(mbPromiseValue), wrap); /* pending reaction */
    m_promise_settle(vm, wrap, state, v); /* queues the one hop */
}

static MObject* element_box_new(VM* vm, int kind, int rev, uint32_t index,
                                MObject* capBox) {
    (void)vm;
    MObject* el = m_object_new();
    m_obj_set_key(el, "kind", m_number_value((double)kind));
    m_obj_set_key(el, "rev", m_number_value((double)rev));
    m_obj_set_key(el, "index", m_number_value((double)index));
    m_obj_set_key(el, "cap", m_obj_value(capBox));
    return el;
}

/* the finally arm (registry "finarm"): bound this carries the box
 * {onFinally (maybe-undefined), rev 0 F / 1 R, cap (the result
 * capability box)}. The arm: calls onFinally with no arguments, takes
 * PromiseResolve(%Promise%, result), then wires the mb.resolve /
 * mb.reject endpoints through the promise's own then — exactly the
 * spec's valueThunk / thrower closure pair, settled as plain element
 * arms on the mb capability box. */
static MValue native_promise_finarm(VM* vm, MValue thisv,
                                    MValue* args, uint32_t argc) {
    MObject* fb = m_is_obj(thisv) ? m_as_obj(thisv) : NULL;
    if (!fb) return M_UNDEFINED;
    int rev = (int)m_obj_get_num(fb, "rev");
    MValue v = argc >= 1 ? args[0] : M_UNDEFINED;
    MValue onFinally = m_obj_get_key(fb, "onFinally");
    MObject* mbCap = m_obj_get_obj(fb, "cap");
    if (!mbCap) return M_UNDEFINED;
    MValue mbResolve = m_obj_get_key(mbCap, "resolve");
    MValue mbReject = m_obj_get_key(mbCap, "reject");
    MValue promiseCtor = m_vm_global_at(vm, host_global_index("Promise"));
    int threw = 0;
    if (!m_is_fn(onFinally)) {
        /* not callable → the identity forward (v through F path, the
         * reason through R path), one hop later (node finally order) */
        MValue mbP = m_obj_get_key(mbCap, "promise");
        if (m_is_promise(mbP)) {
            mb_defer_settle(vm, mbP, (uint8_t)(rev == 0 ? 1 : 2), v);
            return M_UNDEFINED;
        }
        MValue r = m_call_absorbing(vm, rev == 0 ? mbResolve : mbReject,
                                    v, &threw);
        if (threw) m_throw(vm, r); /* job absorbs → RP2 rejects; mb
                                       untouched per spec */
        return M_UNDEFINED;
    }
    MValue res = m_call_absorbing_va(vm, onFinally, NULL, 0, &threw);
    if (threw) {
        /* onFinally threw → finally rejects with the thrown error.
         * The lean finally box carries no resolver pair; with an
         * engine promise (always, in this lane) settle rejects
         * directly — hop-for-hop the bound reject's own outcome. */
        MValue mbP = m_obj_get_key(mbCap, "promise");
        if (m_is_promise(mbP)) {
            m_promise_settle(vm, m_as_promise(mbP), 2, res);
            return M_UNDEFINED;
        }
        (void)m_call_absorbing(vm, mbReject, res, &threw);
        return M_UNDEFINED;
    }
    /* PromiseResolve(%Promise%, res) — species out of profile */
    MValue out;
    MValue fail = M_UNDEFINED;
    if (!promise_resolve(vm, promiseCtor, res, &out, &fail)) {
        MValue mbP = m_obj_get_key(mbCap, "promise");
        if (m_is_promise(mbP)) {
            m_promise_settle(vm, m_as_promise(mbP), 2, fail);
            return M_UNDEFINED;
        }
        (void)m_call_absorbing(vm, mbReject, fail, &threw);
        return M_UNDEFINED;
    }
    /* valueThunk/thrower: capture-boxes forwarding the original
     * outcome (kind 5 → resolve mbCap with the stored value, kind 6 →
     * reject mbCap with the stored reason; the thrower always rejects
     * mbCap with whatever the promise rejected with) */
    MObject* t1 = m_object_new();
    m_obj_set_key(t1, "kind", m_number_value((double)(rev == 0 ? 5 : 6)));
    m_obj_set_key(t1, "rev", m_number_value((double)rev));
    m_obj_set_key(t1, "index", m_number_value(0));
    m_obj_set_key(t1, "cap", m_obj_value(mbCap));
    m_obj_set_key(t1, "stored", v);
    MObject* t2 = element_box_new(vm, 7, 1, 0, mbCap);
    MValue elmarm = m_fn_value(m_native_fn_at(vm,
        m_registry_offset(MREG_PROMISE_INTERNAL, 7)));
    MValue vt1 = m_promise_bind_this(vm, elmarm, m_obj_value(t1));
    MValue vt2 = m_promise_bind_this(vm, elmarm, m_obj_value(t2));
    MValue tk;
    int threw2 = 0;
    tk = read_prop_absorbing(vm, out, "then", &threw2);
    if (threw2)
        m_throw(vm, tk); /* spec: onFinallyCall abrupt → job → RP2 reject */
    if (!m_is_fn(tk))
        m_throw_named(vm, "TypeError", "undefined is not a function");
    if (m_is_promise(out) && m_as_fn(tk) == m_native_fn_at(
            vm, m_registry_offset(MREG_PROMISE_METHODS, 0))) {
        /* the intrinsic-then direct lane (see catch) */
        MValue vargs[2] = { vt1, vt2 };
        (void)native_promise_then(vm, out, vargs, 2);
        return M_UNDEFINED;
    }
    int threw3 = 0;
    MValue r2 = m_call_absorbing_this2(vm, tk, out, vt1, vt2, &threw3);
    if (threw3) m_throw(vm, r2); /* spec: abrupt in the Clo → RP2 reject */
    return M_UNDEFINED;
}

/* the combinator family's collector natives : the one
 * bootstrap arms each element with both — promise_run_reaction picks
 * by the element's outcome. Modes ride target->allMode: 1 all, 2 any,
 * 3 allSettled. */
static void combinator_record(VM* vm, MPromise* target, MReaction* r,
                               uint8_t fulfilled, MValue v) {
    if (target->allMode == 2 /* any */) {
        if (fulfilled) { /* first fulfillment wins; the rest settle-guard */
            m_promise_settle(vm, target, 1, v);
        } else {
            m_array_set(target->allResults, r->index, v); /* e.errors is
                index-ordered (node) */
            if (--target->allRemaining == 0) {
                MValue agg = m_error_value(vm, "AggregateError",
                                           "All promises were rejected");
                MValue errKey = m_ptr_value(m_key_ascii("errors"));
                m_object_set(m_as_obj(agg), errKey,
                             m_arr_value(target->allResults));
                m_object_set_attrs(m_as_obj(agg), errKey,
                                   MP_WRITABLE | MP_CONFIGURABLE);
                m_promise_settle(vm, target, 2, agg);
            }
        }
        return;
    }
    if (target->allMode == 3 /* allSettled */) {
        MObject* o = m_object_new();
        m_object_set(o, m_ptr_value(m_key_ascii("status")),
                     m_ptr_value(m_string_new(fulfilled
                         ? "fulfilled" : "rejected",
                         fulfilled ? 9 : 8)));
        m_object_set(o, m_ptr_value(m_string_new(fulfilled ? "value" : "reason",
                                                  fulfilled ? 5 : 6)), v);
        m_array_set(target->allResults, r->index, m_obj_value(o));
        if (--target->allRemaining == 0)
            m_promise_settle(vm, target, 1, m_arr_value(target->allResults));
        return;
    }
    /* all: first rejection wins the target; otherwise record */
    if (!fulfilled) { m_promise_settle(vm, target, 2, v); return; }
    m_array_set(target->allResults, r->index, v);
    if (--target->allRemaining == 0)
        m_promise_settle(vm, target, 1, m_arr_value(target->allResults));
}

static MValue native_promise_all_collect(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv; (void)argc;
    MReaction* r = m_vm_current_reaction(vm);
    if (!r) return M_UNDEFINED; /* outside a reaction drain: ignore */
    MPromise* target = m_as_promise(r->target);
    if (target->state != 0) return M_UNDEFINED; /* settled earlier: ignore */
    if (!target->allResults) return M_UNDEFINED;
    combinator_record(vm, target, r, 1, argc >= 1 ? args[0] : M_UNDEFINED);
    return M_UNDEFINED;
}

static MValue native_promise_all_collect_rej(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv; (void)argc;
    MReaction* r = m_vm_current_reaction(vm);
    if (!r) return M_UNDEFINED; /* outside a reaction drain: ignore */
    MPromise* target = m_as_promise(r->target);
    if (target->state != 0) return M_UNDEFINED; /* settled earlier: ignore */
    if (!target->allResults) return M_UNDEFINED;
    combinator_record(vm, target, r, 0, argc >= 1 ? args[0] : M_UNDEFINED);
    return M_UNDEFINED;
}

static MValue native_promise_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc);

/* the trampoline native for the absorbed combinator collect: coll
 * arrives as arg 0 and the elements answer as an array; every throw
 * inside iter_collect (a getter on @@iterator included — IfAbrupt-
 * RejectPromise, the A2.2 law) surfaces as the absorbed error value
 * the bootstrap rejects the target with */
/* node's GetMethod-path refusal text: "number 5 is not iterable
 * (cannot read property Symbol(Symbol.iterator))" — objects/functions
 * render bare ("object", "function"); primitives, null and undefined
 * carry the value after the typeof word. The ctors throw this text;
 * the combinators reject with it (make_iter_rejection) */
char* iter_refusal_text(VM* vm, MValue v) {
    char buf[224];
    if (v == M_UNDEFINED) {
        snprintf(buf, sizeof buf,
                 "undefined is not iterable (cannot read property "
                 "Symbol(Symbol.iterator))");
    } else if (v == M_NULL) {
        snprintf(buf, sizeof buf,
                 "object null is not iterable (cannot read property "
                 "Symbol(Symbol.iterator))");
    } else if (v == M_TRUE || v == M_FALSE) {
        snprintf(buf, sizeof buf,
                 "boolean %s is not iterable (cannot read property "
                 "Symbol(Symbol.iterator))",
                 v == M_TRUE ? "true" : "false");
    } else if (m_is_number(v)) {
        char* sv = m_str_utf8dup(m_number_string(m_as_double(v)));
        snprintf(buf, sizeof buf,
                 "number %s is not iterable (cannot read property "
                 "Symbol(Symbol.iterator))", sv);
        free(sv);
    } else if (m_is_string(v)) {
        char* sv = m_str_utf8dup(m_as_string(v));
        snprintf(buf, sizeof buf,
                 "string %s is not iterable (cannot read property "
                 "Symbol(Symbol.iterator))", sv);
        free(sv);
    } else if (m_is_fn(v)) {
        snprintf(buf, sizeof buf,
                 "function is not iterable (cannot read property "
                 "Symbol(Symbol.iterator))");
    } else {
        snprintf(buf, sizeof buf,
                 "object is not iterable (cannot read property "
                 "Symbol(Symbol.iterator))");
    }
    (void)vm;
    return strdup(buf); /* the throw/reject sites are one-shot — static */
}


/* IteratorClose for the absorbed combinator drive */
void combinator_iter_close(VM* vm, MValue it) {
    if (!m_is_obj(it)) return;
    MValue retFn = get_prop_key(
        vm, it, m_ptr_value(m_key_ascii("return")));
    if (!m_is_fn(retFn)) return;
    int threw = 0;
    /* the close's own result is discarded (the reject value stays
     * the original iteration error — V8 replaces it with the close
     * error per the spec chain; micro keeps the original).
     * node calls return() with zero
     * arguments (both the sync record's close and
     * the async iterator's close). The close's returned promise, if
     * any, is marked handled — the swallow-whole law means the host
     * must not report it (an unhandled rejection here flips the
     * process exit code). */
    MValue closedP = m_call_absorbing_this0(vm, retFn, it, &threw);
    if (!threw && m_is_promise(closedP))
        m_promise_mark_handled(vm, m_as_promise(closedP));
}


/* the async generator's yielded-promise rejection delivery — the
 * await-at-the-yield-site law (node-probed): a rejected yielded
 * promise resumes the parked body with the
 * reason thrown at the yield statement (catchable by the body's own
 * handlers; an uncaught one converts to the pending request's
 * rejection via the plain async arms). Bound via a box {g: <node>} —
 * minted by the OP_YIELD async promise branch. Fires only while the
 * body is parked at the yield; a stale firing (the generator completed
 * via .return() after the park, or the body already re-resumed) does
 * nothing. */
/* the async-generator resolution arm : the spec's
 * AsyncGeneratorResolve — the yielded/returned value is awaited, and
 * the unwrapped value is boxed {value, done}; a rejection travels the
 * rejection rail with the original reason. The box rides `this`:
 * {p: <promise>, done: 0|1, reject: 0|1} — minted by ag_resolve_req */
static MValue native_gen_result_box(VM* vm, MValue thisv,
                                    MValue* args, uint32_t argc) {
    (void)argc;
    if (!m_is_obj(thisv))
        return M_UNDEFINED;
    MObject* box = m_as_obj(thisv);
    MValue* pV = m_object_find(box, m_ptr_value(m_key_ascii("p")));
    MValue* doneV = m_object_find(box, m_ptr_value(m_key_ascii("done")));
    MValue* rejV = m_object_find(box, m_ptr_value(m_key_ascii("reject")));
    if (!pV || !m_is_promise(*pV)) return M_UNDEFINED;
    MPromise* p = m_as_promise(*pV);
    int rej = rejV && m_is_bool(*rejV) ? (*rejV == M_TRUE) : 0;
    if (rej) {
        m_promise_settle(vm, p, 2, argc >= 1 ? args[0] : M_UNDEFINED);
        return M_UNDEFINED;
    }
    int done = doneV && m_is_number(*doneV) && m_as_double(*doneV) != 0.0;
    m_promise_settle(vm, p, 1, m_gen_result(argc >= 1 ? args[0] : M_UNDEFINED, done));
    return M_UNDEFINED;
}

static const MNativeEntry kPromiseInternalNatives[] = {
    {"collect", native_promise_all_collect},
    {"resolve", native_promise_resolve_fn},
    {"reject", native_promise_reject_fn},
    {"finrecover", native_promise_fin_recover},
    {"finrecoverrej", native_promise_fin_recover_rej},
    {"readthen", native_promise_read_then},
    {"collectrej", native_promise_all_collect_rej},
    /* the promise-capability tier : spec NewPromiseCapability
     * support — the element-arm collector, the finally arm, the
     * spec-capability executor, the absorbed typed-Get helper */
    {"elmarm", native_promise_element_arm},   /* 7  */
    {"finarm", native_promise_finarm},        /* 8  */
    {"capaexec", native_promise_capability_executor}, /* 9 */
    {"readkey", native_promise_read_key},     /* 10 */
    /* 11: the AsyncGeneratorResolve box — settles an adopted promise
     * request with the unwrapped {value, done}. The yieldrej
     * arm removed in : every async yield now rides the plain
     * await suspension (Yield(arg) = AsyncGeneratorYield(Await(arg))),
     * so the fulfillment drain lives in m_suspend_resume's yieldDrain
     * path and no rejection-only arm is registered. */
    {"genbox", native_gen_result_box},        /* 11 */
    /* the for-await sync carriage's AsyncFromSyncIterator
     * wrap arms — the unwrap (fulfill) closure mints the fresh
     * iterator-result object; the close (reject) arm runs the spec's
     * closeIterator (return() with no args, outcome swallowed, the
     * capability rejected with the original error) */
    {"aforunwrap", native_afor_wrap_unwrap},  /* 12 */
    {"aforclose", native_afor_wrap_close},    /* 13 */
};

static const MNativeEntry kPromiseMethodNatives[] = {
    {"then", native_promise_then},
    {"catch", native_promise_catch},
    {"finally", native_promise_finally},
};

static const MNativeEntry kPromiseCtorNatives[] = {
    {"Promise", native_promise_ctor},
};

static MValue native_promise_resolve(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* spec sec-promise-resolve: Type(F) not Object → TypeError */
    MValue C = thisv;
    if (!spec_is_object(C))
        m_throw_named(vm, "TypeError", "PromiseResolve called on non-object");
    MValue x = argc > 0 ? args[0] : M_UNDEFINED;
    MValue out;
    MValue fail;
    if (!promise_resolve(vm, C, x, &out, &fail))
        m_throw(vm, fail); /* spec: capability abrupt propagates out */
    return out;
}



/* — the spec NewPromiseCapability-shaped combinator bootstrap —
 * Interleaved iterator drive (GetIterator → per-element Call(
 * promiseResolve) → Invoke(.then)) — the spec's performpromiseall
 * algorithm shape, with the close matrix the [[done]] bookkeeping
 * dictates (get/call abrupts on the iterator close it; next()-call
 * and value-get abrupts mark [[done]] and do not close; the whole
 * record is absorbed so every abrupt rejects the capability instead
 * of escaping). Modes: 1 all, 2 race, 3 any, 4 allSettled. */
static MValue promise_combinator_bootstrap(VM* vm, MValue thisv,
                                           MValue* args, uint32_t argc,
                                           uint8_t mode, const char* name) {
    MValue C = thisv;
    /* node: "Promise.<name> called on non-object" — sync TypeError */
    if (!spec_is_object(C)) {
        char buf[112];
        snprintf(buf, sizeof buf, "Promise.%s called on non-object", name);
        m_throw_named(vm, "TypeError", "%s", buf);
    }
    MPromiseCap cap;
    MValue fail;
    if (!promise_capability(vm, C, &cap, &fail))
        m_throw(vm, fail); /* spec: capability abrupt propagates out */
    /* GetPromiseResolve(C) — spec order: before GetIterator. Abrupt →
     * reject the capability with the abrupt value (no iterator exists,
     * no close); a truthy-but-non-function resolve → TypeError
     * (node: "resolve is not a function") */
    int gthr = 0;
    MValue promiseResolve = read_prop_absorbing(vm, C, "resolve", &gthr);
    if (gthr) {
        cap_reject_swallow(vm, cap.reject, promiseResolve);
        return cap.promise;
    }
    if (!m_is_fn(promiseResolve)) {
        cap_reject_swallow(vm, cap.reject,
                           m_error_value(vm, "TypeError",
                                         "resolve is not a function"));
        return cap.promise;
    }
    MObject* capBox = cap.box;
    MArray* results = m_array_new();
    m_obj_set_key(capBox, "results", m_arr_value(results));
    m_obj_set_key(capBox, "remaining", m_number_value(1.0));
    MValue input = argc > 0 ? args[0] : M_UNDEFINED;
    /* GetIterator(input, sync) — absorbed; abrupt → capability reject
     * (no iterator existed yet — no close, node-true) */
    int threw = 0;
    int gthrew = 0;
    MValue itMethod = m_call_absorbing2(vm,
        m_fn_value(m_native_fn_at(vm,
            m_registry_offset(MREG_PROMISE_INTERNAL, 10))),
        input, iter_boot_symbol(vm), &gthrew);
    if (gthrew) {
        /* GetIterator's Get abruptly completed: node rejects the
         * capability with the abrupt value — no iterator exists, no
         * close is possible */
        cap_reject_swallow(vm, cap.reject, itMethod);
        return cap.promise;
    }
    if (!m_is_fn(itMethod)) {
        char* txt = iter_refusal_text(vm, input);
        MValue err = m_error_value(vm, "TypeError", txt);
        free(txt);
        cap_reject_swallow(vm, cap.reject, err);
        return cap.promise;
    }
    threw = 0;
    MValue it = m_call_absorbing_this2(vm, itMethod, input,
                                       M_UNDEFINED, M_UNDEFINED, &threw);
    if (threw) {
        cap_reject_swallow(vm, cap.reject, it);
        return cap.promise;
    }
    /* spec GetIterator's Type check: the method's return must be an
     * Object — a primitive iterator value rejects with the TypeError
     * (node: "Result of the Symbol.iterator method is not an object") */
    if (!m_is_obj(it) && !m_is_fn(it) && !m_is_arr(it)) {
        cap_reject_swallow(vm, cap.reject,
            m_error_value(vm, "TypeError",
                          "Result of the Symbol.iterator method is not an object"));
        return cap.promise;
    }
    uint32_t index = 0;
    for (;;) {
        /* IteratorStep — abrupt → [[done]] = true → no close */
        int nrthrew = 0;
        MValue nextFn = get_prop_key(vm, it, m_ptr_value(m_key_ascii("next")));
        if (!m_is_fn(nextFn)) {
            cap_reject_swallow(vm, cap.reject,
                m_error_value(vm, "TypeError",
                    "Iterator next is not callable (Mikro profile text)"));
            return cap.promise;
        }
        MValue nextRes = m_call_absorbing_this2(vm, nextFn, it,
                                                M_UNDEFINED, M_UNDEFINED,
                                                &nrthrew);
        if (nrthrew) {
            cap_reject_swallow(vm, cap.reject, nextRes);
            return cap.promise;
        }
        if (!m_is_obj(nextRes)) {
            char msg[192];
            snprintf(msg, sizeof msg,
                     "Iterator result %s is not an object",
                     m_str_utf8dup(m_inspect(vm, nextRes)));
            cap_reject_swallow(vm, cap.reject,
                               m_error_value(vm, "TypeError", msg));
            return cap.promise;
        }
        /* IteratorComplete — absorbed; abrupt → [[done]] = true → reject */
        int doneThrow = 0;
        MValue doneV = read_prop_absorbing(vm, nextRes, "done", &doneThrow);
        if (doneThrow) {
            cap_reject_swallow(vm, cap.reject, doneV);
            return cap.promise;
        }
        if (m_truthy(doneV))
            break;
        /* remainingElementsCount++ */
        m_obj_set_key(capBox, "remaining",
                      m_number_value(m_obj_get_num(capBox, "remaining") + 1));
        /* IteratorValue — absorbed; abrupt → [[done]] = true → reject */
        int vthrew = 0;
        MValue value = read_prop_absorbing(vm, nextRes, "value", &vthrew);
        if (vthrew) {
            cap_reject_swallow(vm, cap.reject, value);
            return cap.promise;
        }
        /* Call(promiseResolve, C, « value ») — abrupt → IteratorClose → reject */
        int pcThrow = 0;
        MValue nextPromise = m_call_absorbing_this1(vm, promiseResolve, C,
                                                    value, &pcThrow);
        if (pcThrow) {
            combinator_iter_close(vm, it);
            cap_reject_swallow(vm, cap.reject, nextPromise);
            return cap.promise;
        }
        /* the resolve-element boxes — the spec mixes fresh per-element
         * closures with the capability's own functions per combinator:
         * all: fulfilledSteps fresh, onRejected = cap.reject (raw)
         * any: onFulfilled = cap.resolve (raw), rejectedSteps fresh
         * race: cap.resolve and cap.reject (raw, both)
         * allSettled: both fresh, sharing one [[AlreadyCalled]] per element
         * The fresh closures are the bound element boxes; the shared
         * `seen` record is the [[AlreadyCalled]] flag */
        MValue tf1, tf2;
        if (mode == 2) {
            tf1 = cap.resolve;
            tf2 = cap.reject;
        } else {
            MValue elmarm =
                m_fn_value(m_native_fn_at(vm,
                    m_registry_offset(MREG_PROMISE_INTERNAL, 7)));
            MObject* seen = m_object_new();
            m_obj_set_key(seen, "acted", m_number_value(0));
            MValue boundF = M_UNDEFINED, boundR = M_UNDEFINED;
            if (mode == 1 || mode == 4) {
                MObject* elF = element_box_new(vm, (int)mode, 0, index,
                                               capBox);
                m_obj_set_key(elF, "seen", m_obj_value(seen));
                boundF = m_promise_bind_this(vm, elmarm, m_obj_value(elF));
            }
            if (mode == 3 || mode == 4) {
                MObject* elR = element_box_new(vm, (int)mode, 1, index,
                                               capBox);
                m_obj_set_key(elR, "seen", m_obj_value(seen));
                boundR = m_promise_bind_this(vm, elmarm, m_obj_value(elR));
            }
            tf1 = (mode == 3) ? cap.resolve : boundF;
            tf2 = (mode == 1) ? cap.reject : boundR;
        }
        /* Invoke(nextPromise, "then", « elF, elR ») — abrupt →
         * IteratorClose → reject */
        int gthrew = 0;
        MValue thenFn = read_prop_absorbing(vm, nextPromise, "then", &gthrew);
        if (gthrew) {
            combinator_iter_close(vm, it);
            cap_reject_swallow(vm, cap.reject, thenFn);
            return cap.promise;
        }
        if (!m_is_fn(thenFn)) {
            char buf[160];
            if (thenFn == M_UNDEFINED)
                snprintf(buf, sizeof buf, "undefined is not a function");
            else if (thenFn == M_NULL)
                snprintf(buf, sizeof buf, "null is not a function");
            else
                snprintf(buf, sizeof buf, "%s is not a function",
                         m_str_utf8dup(m_value_string(thenFn)));
            combinator_iter_close(vm, it);
            cap_reject_swallow(vm, cap.reject,
                               m_error_value(vm, "TypeError", buf));
            return cap.promise;
        }
        int ihthrew = 0;
        MValue sent = m_call_absorbing_this2(vm, thenFn, nextPromise,
                                             tf1, tf2, &ihthrew);
        if (ihthrew) {
            combinator_iter_close(vm, it);
            cap_reject_swallow(vm, cap.reject, sent);
            return cap.promise;
        }
        index++;
    }
    /* loop drained — one compensation decrement (the seed's) */
    {
        double rem = m_obj_get_num(capBox, "remaining") - 1;
        m_obj_set_key(capBox, "remaining", m_number_value(rem));
        if (rem <= 0) {
            if (mode == 2 /* race — no aggregate */) {
                return cap.promise;
            }
            if (mode == 3 /* any */) {
                /* every element settled synchronously — the element
                 * arms never reach the zero-decrement settle (their
                 * floor is the seed level 1), so the aggregate rides
                 * this arm. Build it from the recorded results
                 * (index-ordered) — the empty literal was only right
                 * for the zero-element case, which the recorded
                 * (empty) results also serve */
                MValue agg = m_error_value(vm, "AggregateError",
                                           "All promises were rejected");
                MValue errKey = m_ptr_value(m_key_ascii("errors"));
                MValue rsv = m_object_get(capBox, m_ptr_value(m_key_ascii("results")));
                m_object_set(m_as_obj(agg), errKey, rsv);
                m_object_set_attrs(m_as_obj(agg), errKey,
                                   MP_WRITABLE | MP_CONFIGURABLE);
                cap_reject_swallow(vm, cap.reject, agg);
                return cap.promise;
            }
            /* all / allSettled — values array (msf-empty ok) */
            cap_settle(vm, cap.resolve, cap.reject, m_arr_value(results));
        }
    }
    return cap.promise;
}

static MValue native_promise_all(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    return promise_combinator_bootstrap(vm, thisv, args, argc, 1, "all");
}

static MValue native_promise_any(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    return promise_combinator_bootstrap(vm, thisv, args, argc, 3, "any");
}

static MValue native_promise_all_settled(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    return promise_combinator_bootstrap(vm, thisv, args, argc, 4, "allSettled");
}

/* race: the first element's outcome wins — the element arm forwards the
 * outcome straight into the capability's resolver (AlreadyResolved-
 * guarded), so an empty input leaves the promise pending forever,
 * node's shape (the process exits cleanly once the loop drains). */
static MValue native_promise_race(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    return promise_combinator_bootstrap(vm, thisv, args, argc, 2, "race");
}

/* Promise.try — fn(...args) with fn's outcome adopted 1:1;
 * a plain value fulfills immediately at the call (node: try's
 * continuation outruns race's element jobs). The receiver C runs the
 * full NewPromiseCapability law — the promise comes out constructed
 * from C (subclass receivers mint subclass instances, the
 * shape the all/any/allSettled combinators carry; a throwing C
 * propagates out raw, Promise.try is sync on that path). */
static MValue native_promise_try(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MValue C = thisv;
    /* node: "Promise.try called on non-object" — sync TypeError */
    if (!spec_is_object(C))
        m_throw_named(vm, "TypeError", "Promise.try called on non-object");
    MPromiseCap cap;
    MValue fail;
    if (!promise_capability(vm, C, &cap, &fail))
        m_throw(vm, fail); /* spec: capability abrupt propagates out */
    if (argc == 0 || !m_is_fn(args[0]))
        m_throw_named(vm, "TypeError",
                      "Promise.try requires a function (Mikro profile)");
    int threw = 0;
    MValue res = m_call_absorbing_va(vm, args[0], argc >= 2 ? &args[1] : NULL,
                                     argc >= 1 ? argc - 1 : 0, &threw);
    if (threw)
        cap_reject_swallow(vm, cap.reject, res); /* the capability's reject adopts the abrupt */
    else if (m_is_promise(res))
        m_promise_adopt(vm, m_as_promise(cap.promise), m_as_promise(res));
    else
        cap_settle(vm, cap.resolve, cap.reject, res); /* plain value fulfills at the call */
    return cap.promise;
}

static MValue native_promise_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    MPromise* p = m_promise_new();
    /* the executor is required and must be callable (node: TypeError,
     * V8's exact message shape) */
    if (argc == 0)
        m_throw_named(vm, "TypeError",
                      "Promise resolver undefined is not a function");
    if (!m_is_fn(args[0])) {
        MString* shown = m_value_string(args[0]);
        m_throw_named(vm, "TypeError",
                      "Promise resolver %s is not a function",
                      m_str_utf8dup(shown));
    }
    /* the executor runs synchronously with (resolve, reject) trampolines,
     * each bound to this promise as a spliced first argument; an executor
     * that throws rejects the promise */
    MValue argv[2];
    m_promise_resolvers(vm, p, &argv[0], &argv[1]);
    int threw = 0;
    MValue res = m_call_absorbing2(vm, args[0], argv[0], argv[1], &threw);
    if (threw) {
        /* spec 27.5.3.1: the abrupt travels through the pair's reject
         * resolver — a latched pair (resolve was already called)
         * swallows it; the promise keeps whatever the resolver did */
        int t2 = 0;
        (void)m_call_absorbing(vm, argv[1], res, &t2);
    }
    return m_promise_value(p);
}

static MValue native_promise_with_resolvers(VM* vm, MValue thisv,
                                             MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    /* sec-promise.withresolvers: this is the constructor C; IsConstructor(C)
     * is false → TypeError; NewPromiseCapability(C) mints the pair */
    if (!m_is_constructor(vm, thisv))
        m_throw_named(vm, "TypeError",
                      "Promise.withResolvers called on a non-constructor");
    MPromiseCap cap;
    MValue fail;
    if (!promise_capability(vm, thisv, &cap, &fail))
        m_throw(vm, fail); /* spec: capability abrupt propagates out */
    MObject* r = m_object_new();
    r->proto = m_object_proto_object(); /* OrdinaryObjectCreate(%Object.prototype%) */
    m_object_set(r, m_ptr_value(m_string_ascii("promise")), cap.promise);
    m_object_set(r, m_ptr_value(m_string_ascii("resolve")), cap.resolve);
    m_object_set(r, m_ptr_value(m_string_ascii("reject")), cap.reject);
    return m_obj_value(r);
}

static MValue native_promise_reject(VM* vm, MValue thisv, MValue* args,
                                    uint32_t argc) {
    /* spec sec-promise-reject: Type(F) not Object → TypeError; then
     * NewPromiseCapability(F); then a rejection settled with the
     * argument as-is (never adopting it) */
    MValue C = thisv;
    if (!spec_is_object(C))
        m_throw_named(vm, "TypeError", "PromiseReject called on non-object");
    MPromiseCap cap;
    MValue fail;
    if (!promise_capability(vm, C, &cap, &fail))
        m_throw(vm, fail); /* spec: capability abrupt propagates out */
    int threw = 0;
    MValue r = m_call_absorbing(vm, cap.reject,
                                argc >= 1 ? args[0] : M_UNDEFINED, &threw);
    if (threw) m_throw(vm, r); /* spec: abrupt propagates out of reject */
    /* settle already noted the tentative-unhandled (reactions empty at
     * settle) — a later .catch can still claim it */
    return cap.promise;
}

static const MNativeEntry kPromiseStatics[] = {
    {"resolve", native_promise_resolve},
    {"reject", native_promise_reject},
    {"all", native_promise_all},
    {"any", native_promise_any},
    {"allSettled", native_promise_all_settled},
    {"race", native_promise_race},
    {"try", native_promise_try},
    /* (the reliability sweep): the {promise, resolve, reject}
     * triple — node {{ undefined chains replace callback-pair dances
     * in modern bundled libs */
    {"withResolvers", native_promise_with_resolvers},
};

/* (the reliability sweep): Map.groupBy — the same grouping
 * walk as Object.groupBy, but the buckets ride the real Map (the raw
 * callback result is the key, never ToPropertyKey'd) */
static const MNativeEntry kMapStatics[] = {
    {"groupBy", native_map_group_by},
};

const MNativeEntry* m_map_statics(uint32_t* count) {
    *count = sizeof kMapStatics / sizeof kMapStatics[0];
    return kMapStatics;
}

const MNativeEntry* m_promise_ctor(uint32_t* count) {
    *count = sizeof kPromiseCtorNatives / sizeof kPromiseCtorNatives[0];
    return kPromiseCtorNatives;
}

const MNativeEntry* m_promise_statics(uint32_t* count) {
    *count = sizeof kPromiseStatics / sizeof kPromiseStatics[0];
    return kPromiseStatics;
}

const MNativeEntry* m_promise_methods(uint32_t* count) {
    *count = sizeof kPromiseMethodNatives / sizeof kPromiseMethodNatives[0];
    return kPromiseMethodNatives;
}

const MNativeEntry* m_promise_internal(uint32_t* count) {
    *count = sizeof kPromiseInternalNatives / sizeof kPromiseInternalNatives[0];
    return kPromiseInternalNatives;
}


/* Array.from : the spec order — the iterable
 * path first (any @@iterator carrier), else the array-like path
 * (length ToLength'd: {} is [], {length: 2} reads indices), the fast
 * containers as ever. mapFn rides every path — (elem, i) with the
 * optional thisArg. The plain-object array-like reads stay own-prop
 * (no proto walk, no getters — the documented simplification). */
static MValue native_array_from(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (argc == 0)
        m_throw_named(vm, "TypeError", "Array.from requires an argument");
    MValue src = args[0];
    /* spec 23.1.2.1: the mapper is validated before the source fork —
     * IsCallable(mapper) or undefined, nothing else passes */
    MValue mapFn = M_UNDEFINED;
    if (argc >= 2 && args[1] != M_UNDEFINED) {
        if (!m_is_fn(args[1]))
            m_throw_named(vm, "TypeError",
                          "Array.from mapFn must be a function");
        mapFn = args[1];
    }
    MValue thisArg = argc >= 3 ? args[2] : M_UNDEFINED;
    MValue iterSym = iter_boot_symbol(vm);
    /* spec GetMethod(items, @@iterator): absent/null/undefined -> undefined
     * (array-like fork); a truthy non-callable throws TypeError (spec
     * GetMethod law); getter abrupts propagate */
    MValue method = get_prop_key(vm, src, iterSym);
    if (method != M_UNDEFINED && method != M_NULL && !m_is_fn(method))
        m_throw_named(vm, "TypeError",
                      "%s is not a function",
                      m_str_utf8dup(
                          m_string_ascii("The value of @@iterator is")));
    if (m_is_fn(method)) {
        /* —— the iterator path (spec steps 6-7) ——
         * ctor law first: IsConstructor(C) -> Construct(C) with no args
         * (an abrupt propagates without close — no record exists yet);
         * else ArrayCreate(0). Then the loop: IteratorStepValue -> done?
         * (final Set of length, return) -> mapping (mapper abrupt ->
         * IteratorClose then propagate) -> CreateDataPropertyOrThrow
         * (abrupt -> IteratorClose then propagate). The mapper runs
         * during traversal — element reads interleave with mapper
         * side effects (the elements-updated-after row pins it). */
        MValue array;
        if (m_is_constructor(vm, thisv)) {
            int threw = 0;
            array = m_construct_absorbing(vm, thisv, NULL, 0, &threw);
            if (threw) m_throw(vm, array);
        } else {
            array = m_arr_value(m_array_new());
        }
        MValue it = m_call_value(vm, method, src, NULL, 0);
        if (!spec_is_object(it))
            m_throw_named(vm, "TypeError",
                          "Result of the Symbol.iterator method is not an object");
        MValue nextK = m_ptr_value(m_string_ascii("next"));
        uint32_t k = 0;
        for (;;) {
            MValue nextFn = get_prop_key(vm, it, nextK);
            if (!m_is_fn(nextFn))
                /* spec: the next() read abrupt (non-callable) is not
                 * wrapped in IfAbruptCloseIterator — propagates raw */
                m_throw_named(vm, "TypeError",
                              "Iterator next is not a function");
            MValue res = m_call_value(vm, nextFn, it, NULL, 0);
            if (!spec_is_object(res))
                m_throw_named(vm, "TypeError",
                              "Iterator result %s is not an object",
                              m_str_utf8dup(m_inspect(vm, res)));
            if (m_truthy(get_prop_key(vm, res,
                    m_ptr_value(m_string_ascii("done"))))) {
                /* done: Set(array, "length", F(k), true) then return —
                 * the iterator is complete; the set's abrupt (a poisoned
                 * prototype length setter) propagates, no close needed */
                m_vm_set_prop(vm, array, "length",
                              m_number_value((double)k));
                return array;
            }
            MValue kValue = get_prop_key(vm, res,
                    m_ptr_value(m_string_ascii("value")));
            MValue mappedValue = kValue;
            if (mapFn != M_UNDEFINED) {
                int threw = 0;
                mappedValue = m_call_absorbing_this2(vm, mapFn, thisArg,
                                                     kValue,
                                                     m_number_value((double)k),
                                                     &threw);
                if (threw) {
                    /* the mapper abrupt closes the iterator (spec
                     * IfAbruptCloseIterator) then propagates with identity */
                    combinator_iter_close(vm, it);
                    m_throw(vm, mappedValue);
                }
            }
            MValue err = M_UNDEFINED;
            if (!fa_define_index(vm, array, (double)k, mappedValue, &err)) {
                combinator_iter_close(vm, it);
                m_throw(vm, err);
            }
            k++;
        }
    }
    /* —— the array-like path (spec steps 8-13) ——
     * ToObject first (undefined/null reject), ToLength(ToNumber(length)),
     * then the ctor law with « F(length) »; per element Get + inline map
     * + CreateDataPropertyOrThrow; the map has no iterator to close. */
    if (src == M_NULL || src == M_UNDEFINED)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    /* LengthOfArrayLike: OrdinaryGet("length") -> ToNumber -> ToLength */
    MString* lenK = m_key_ascii("length");
    MValue lenV = get_prop_key(vm, src, m_ptr_value(lenK));
    double d = m_to_number_value(vm, lenV); /* ToNumber unconditionally (spec) */
    if (!(d >= 0)) d = 0; /* NaN/negative -> 0, per ToLength */
    if (d != trunc(d)) d = trunc(d);
    if (d > 4294967295.0) d = 4294967295.0;
    uint32_t n = (uint32_t)d;
    MValue array;
    if (m_is_constructor(vm, thisv)) {
        int threw = 0;
        MValue larg[1] = { m_number_value(d) };
        array = m_construct_absorbing(vm, thisv, larg, 1, &threw);
        if (threw) m_throw(vm, array);
    } else {
        MArray* r = m_array_new();
        m_array_resize(r, n);
        array = m_arr_value(r);
    }
    for (uint32_t i = 0; i < n; i++) {
        MValue kValue = get_prop_key(vm, src,
                                     m_ptr_value(m_number_string((double)i)));
        MValue mappedValue = kValue;
        if (mapFn != M_UNDEFINED) {
            int threw = 0;
            mappedValue = m_call_absorbing_this2(vm, mapFn, thisArg, kValue,
                                                 m_number_value((double)i),
                                                 &threw);
            if (threw) m_throw(vm, mappedValue);
        }
        MValue err = M_UNDEFINED;
        if (!fa_define_index(vm, array, (double)i, mappedValue, &err))
            m_throw(vm, err);
    }
    m_vm_set_prop(vm, array, "length", m_number_value(d));
    return array;
}

/* ═══ the ES2026 Math.sumPrecise tier ═══
 * Math.sumPrecise(items) — the spec algorithm (es-262, 21.3.2.34
 * "Math.sumPrecise (items )", fetched from tc39.es — the proposal
 * text is the implementation law; node 26 implements it behind
 * --js-sum-precise):
 *
 * 1. RequireObjectCoercible(items) — undefined/null → TypeError.
 * 2. iteratorRecord = ? GetIterator(items, sync). Abrupt propagates
 * (no close — the record doesn't exist yet).
 * 3. state = minus-zero; count = 0.
 * 4. Repeat:
 * next = ? IteratorStepValue(iteratorRecord) (abrupt/next-result
 * shape propagates — no close)
 * count += 1; if count ≥ 253 → RangeError, IteratorClose(record,
 * error) swallowed, throw.
 * if next is not a Number → TypeError, IteratorClose(record,
 * error) swallowed, throw.
 * state machine: NaN → not-a-number; +∞ (−∞ seen ⇒ not-a-number;
 * else plus-infinity); −∞ mirror; else n not −0𝔽 and
 * state ∈ {minus-zero, finite} ⇒ state = finite, sum += ℝ(n).
 * 5. minus-zero → −0𝔽; plus-infinity → +∞𝔽; minus-infinity → −∞𝔽;
 * not-a-number → NaN; else 𝔽(sum).
 *
 * The sum itself is accumulated in an exact dyadic superaccumulator
 * (two unsigned 2-adic accumulators — pos/neg — of 40 uint64 words;
 * bit(i) = 2^(i-1075) place value; finite doubles are 53-bit
 * integers at word/bit offset E (biased exponent; subnormals at 0),
 * so the total is always exact regardless of exponent span; the
 * final step subtracts and rounds-to-nearest-even once into a
 * double). The result is 𝔽(sum) for every input, so mikro agrees
 * with any spec-conforming implementation bit-for-bit — V8
 * included (microtask/interleaving is irrelevant; the summation is
 * deterministic).
 *
 * • Values are TypeError'd if not Numbers — unlike V8's dense-array
 * fast path (which returns NaN for explicit `undefined` elements).
 * Spec and every other V8 path (holes, Set, custom iterators,
 * string/symbol/bigint/object inputs) throw TypeError; the
 * dense-array arm is a V8 bug, not replicated (documented
 * deviation).
 * • iterator.return() on the two closing paths is called with zero
 * arguments and its outcome is swallowed whole (node-true,
 * probed: close throws/non-object after a non-Number element →
 * the original TypeError stands; done/value/next abrupts never
 * close).
 * • RequireObjectCoercible's message: "Cannot convert undefined or
 * null to object" (mikro's form — V8: "Math.sumPrecise called on
 * null or undefined" — accepted cosmetic class).
 * • Math.sumPrecise.length === undefined (the resident-native
 * blanket); fn.name === "sumPrecise" (native registry law).
 * • The 2^53 element cap is spec-only (unreachable in practice —
 * node infinite-loops below it like any engine); implemented
 * anyway, close-then-RangeError as spec'd.
 * • The vendored test262 carries sumPrecise rows (vendored
 * the ES2025/2026 shipped surface); pinned by the corpus pin (node
 * --js-sum-precise generates the .expected).
 * ─────────────────────────────────────────────────────────────── */
#define SP_WORDS 40
typedef struct { uint64_t w[SP_WORDS]; } SPAccum;

/* add the 53-bit mantissa `m` at bit offset `i0` (place value
 * 2^(i0-1075)); the accumulator is two's-magnitude unsigned */
static void sp_accum_add(SPAccum* acc, uint64_t m, uint32_t i0) {
    uint32_t word = i0 >> 6, bit = i0 & 63;
    uint64_t parts[2];
    if (bit == 0) { parts[0] = m; parts[1] = 0; }
    else { parts[0] = m << bit; parts[1] = m >> (64 - bit); }
    uint64_t carry = 0;
    for (uint32_t j = 0; j < 3; j++) {
        uint32_t idx = word + j;
        uint64_t add = (j < 2) ? parts[j] : 0ULL;
        if (idx >= SP_WORDS) break;
        uint64_t a = acc->w[idx];
        uint64_t s = a + add;
        uint64_t c = (s < a);
        s = s + carry;
        if (s < carry) c++;
        acc->w[idx] = s;
        carry = c;
    }
    /* grow into the headroom — total growth is ≤ 53 bits (count ≤ 2^53,
     * each element ≤ 2^1024·2), far inside SP_WORDS */
    for (uint32_t idx = word + 3; idx < SP_WORDS && carry; idx++) {
        uint64_t s = acc->w[idx] + carry;
        carry = (s < carry) ? 1 : 0;
        acc->w[idx] = s;
    }
}

static void sp_accum_sub(SPAccum* out, const SPAccum* a,
                         const SPAccum* b) {
    uint64_t borrow = 0;
    for (uint32_t i = 0; i < SP_WORDS; i++) {
        uint64_t d = a->w[i] - b->w[i] - borrow;
        borrow = (a->w[i] < b->w[i]) ? 1
                 : ((a->w[i] == b->w[i]) ? borrow : 0);
        out->w[i] = d;
    }
}

static int sp_accum_cmp(const SPAccum* a, const SPAccum* b) {
    for (int i = SP_WORDS - 1; i >= 0; i--) {
        if (a->w[i] != b->w[i]) return a->w[i] > b->w[i] ? 1 : -1;
    }
    return 0;
}

/* highest set bit index, or -1 */
static int sp_accum_msb(const SPAccum* x) {
    for (int i = SP_WORDS - 1; i >= 0; i--) {
        if (x->w[i]) {
            uint64_t v = x->w[i];
            int b = 63;
            while (!(v & (1ULL << b))) b--;
            return i * 64 + b;
        }
    }
    return -1;
}

/* |pos − neg|, rounded to nearest even, with the exact-zero law
 * (the caller's minus-zero state never reaches here) */
static double sp_finish(const SPAccum* pos, const SPAccum* neg) {
    int cmp = sp_accum_cmp(pos, neg);
    if (cmp == 0) return 0.0; /* exact cancellation → +0 (rn law) */
    int sign = cmp > 0 ? 1 : -1;
    SPAccum mag;
    if (cmp > 0) sp_accum_sub(&mag, pos, neg);
    else sp_accum_sub(&mag, neg, pos);
    int h = sp_accum_msb(&mag);
    int e = h - 1075; /* unbiased exponent of the MSB */
    if (e > 1023) return sign == 1 ? INFINITY : -INFINITY;
    uint64_t kept, biased;
    if (e >= -1022) {
        /* normal result: keep bits [h-52, h] (53 bits) */
        kept = 0;
        for (int i = h; i >= h - 52; i--)
            kept = (kept << 1) | ((mag.w[i >> 6] >> (i & 63)) & 1ULL);
        uint64_t sticky = 0;
        for (int i = h - 54; i >= 0; i--)
            sticky |= (mag.w[i >> 6] >> (i & 63)) & 1ULL;
        int round = (int)((mag.w[(h - 53) >> 6] >> ((h - 53) & 63)) & 1ULL);
        if (round && (sticky || (kept & 1))) kept++;
        if (kept == (1ULL << 53)) {
            kept = 0; e++;
            if (e > 1023) return sign == 1 ? INFINITY : -INFINITY;
        }
        biased = (uint64_t)(e + 1023);
        uint64_t bits = (biased << 52) | (kept & ((1ULL << 52) - 1));
        if (sign < 0) bits |= (1ULL << 63);
        double out;
        memcpy(&out, &bits, 8);
        return out;
    }
    /* subnormal (or zero): value = mag × 2^-1075; mantissa is
     * value × 2^1074 = mag/2 — at most one fractional bit, an exact
     * tie, resolved round-to-even */
    uint64_t m = mag.w[0] >> 1;          /* h ≤ 52 here, mag fits word 0 */
    if (mag.w[0] & 1) {                  /* exact tie k.5 → round to even */
        if (m & 1) m += 1;
    }
    kept = m;                            /* ≤ 2^52 */
    biased = 0;
    if (kept == (1ULL << 52)) { biased = 1; kept = 0; } /* rounds up to min normal */
    uint64_t bits = (biased << 52) | kept;
    if (sign < 0) bits |= (1ULL << 63);
    double out;
    memcpy(&out, &bits, 8);
    return out;
}

enum { SP_MINUS_ZERO = 0, SP_FINITE, SP_PLUS_INF, SP_MINUS_INF, SP_NAN };

MValue m_math_sum_precise(VM* vm, MValue thisv, MValue* args,
                          uint32_t argc) {
    (void)thisv;
    MValue items = argc >= 1 ? args[0] : M_UNDEFINED;
    if (items == M_UNDEFINED || items == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    MValue iterSym = iter_boot_symbol(vm);
    MValue method = (m_is_obj(items) || m_is_arr(items) || m_is_set(items) ||
                     m_is_map(items) || m_is_string(items) ||
                     m_is_fn(items) || m_is_typedarray(items))
        ? get_prop_key(vm, items, iterSym)
        : M_UNDEFINED;
    if (!m_is_fn(method))
        m_throw_named(vm, "TypeError", "%s is not iterable",
                      m_str_utf8dup(m_is_string(items)
                          ? m_value_string(items)
                          : m_inspect(vm, items)));
    MValue it = m_call_value(vm, method, items, NULL, 0);
    if (!spec_is_object(it))
        m_throw_named(vm, "TypeError",
                      "Result of the Symbol.iterator method is not an object");
    /* the NextMethod is captured once, per the record law */
    MValue nextFn = get_prop_key(vm, it,
        m_ptr_value(m_key_ascii("next")));
    if (!m_is_fn(nextFn))
        m_throw_named(vm, "TypeError",
                      "Iterator next is not callable (Mikro profile text)");
    SPAccum pos, neg;
    memset(&pos, 0, sizeof pos);
    memset(&neg, 0, sizeof neg);
    uint8_t state = SP_MINUS_ZERO;
    uint64_t count = 0;
    for (;;) {
        MValue res = m_call_value(vm, nextFn, it, NULL, 0);
        if (!spec_is_object(res))
            m_throw_named(vm, "TypeError",
                          "Iterator result %s is not an object",
                          m_str_utf8dup(m_inspect(vm, res)));
        if (m_truthy(get_prop_key(vm, res,
                m_ptr_value(m_key_ascii("done")))))
            break;
        MValue valueV = get_prop_key(vm, res,
            m_ptr_value(m_key_ascii("value")));
        count++;
        if (count >= ((uint64_t)1 << 53)) {
            (void)m_iterator_close(vm, it, 1); /* swallow: RangeError stands */
            m_throw_named(vm, "RangeError",
                          "Iterator exceeded the maximum number of elements");
        }
        if (!m_is_number(valueV)) {
            (void)m_iterator_close(vm, it, 1); /* swallow: TypeError stands */
            m_throw_named(vm, "TypeError", "Iterator value must be a number");
        }
        if (state == SP_NAN) continue; /* type law still enforced above */
        double n = m_as_double(valueV);
        if (isnan(n)) { state = SP_NAN; continue; }
        if (isinf(n)) {
            if (n > 0) state = (state == SP_MINUS_INF) ? SP_NAN : SP_PLUS_INF;
            else       state = (state == SP_PLUS_INF) ? SP_NAN : SP_MINUS_INF;
            continue;
        }
        /* n is not −0𝔽 (skip) and state ∈ {minus-zero, finite} */
        if (n == 0.0 && signbit(n)) continue;
        if (state == SP_MINUS_ZERO || state == SP_FINITE) {
            state = SP_FINITE;
            uint64_t bits;
            memcpy(&bits, &n, 8);
            uint32_t E = (uint32_t)((bits >> 52) & 0x7ff);
            uint64_t m = bits & 0x000FFFFFFFFFFFFFULL;
            SPAccum* bucket = signbit(n) ? &neg : &pos;
            if (E == 0) {
                sp_accum_add(bucket, m, 1); /* subnormals: value = m × 2^-1074 */
            } else {
                m |= (1ULL << 52);
                sp_accum_add(bucket, m, E);
            }
        }
    }
    switch (state) {
        case SP_NAN: return m_number_value(NAN);
        case SP_PLUS_INF: return m_number_value(INFINITY);
        case SP_MINUS_INF: return m_number_value(-INFINITY);
        case SP_MINUS_ZERO: return m_number_value(-0.0);
        default: return m_number_value(sp_finish(&pos, &neg));
    }
}

/* ═══ the ES2026 Array.fromAsync tier ═══
 * Array.fromAsync(items, mapper?, thisArg?) — an async function: the
 * returned promise settles from the job queue, never synchronously.
 * Node 26 is the law. The implementation rides the promise-job
 * machinery (m_promise_then_internal + bound internal natives) instead
 * of a hand-rolled state machine: one bound box carries the whole
 * record; each Await is a PromiseResolve + .then hop through the
 * internal reaction natives; the async iteration drives one
 * next()/await step per microtask job, like node.
 *
 * • items with @@asyncIterator → the iterator record
 * machinery (raw next() → Await per step), else @@iterator →
 * the sync record wrapped in a synthetic %AsyncFromSyncIterator%
 * object (spec GetIteratorFlattenable, async hint — minted at
 * bootstrap, never observable by user code). The wrapper's
 * next(): raw sync next() (zero args, absorbing) → sync abrupt:
 * IteratorClose(sync record) + rejected promise with the abrupt;
 * then the wrapped steps — object check (non-object → close +
 * reject TypeError), done read, value read (each abrupt → close +
 * reject the abrupt) — and otherwise resolve with a fresh plain
 * {value, done} (CreateIteratorResultObject law). fromAsync's
 * IfAbruptCloseAsyncIterator then closes the wrapper a second
 * time: a sync next-throw / result-getter / non-object abrupt
 * calls the user's return() twice, exactly node 26 (probed);
 * mapper-level abrupts close once. Sync return() is called with
 * zero arguments (V8's close call law, probed).
 * • items with neither (any value, incl. primitives) →
 * array-like path: ToObject first (undefined/null reject with
 * "Cannot convert undefined or null to object"), then
 * LengthOfArrayLike (ToLength(ToNumber(length))); holes are
 * mapped as undefined.
 * • mapper (thisArg) → mappedValue = Call(mapper, thisArg,
 * « value, k »); mappedValue is awaited (async mapping node-true).
 * • iterator path result: if IsConstructor(this) → Construct(this)
 * with no args; else ArrayCreate(0). array-like path: Construct(
 * this, « length ») / ArrayCreate(length).
 * • Promise elements are awaited in every path (node 26 probes:
 * async-gen yields, sync iterable elements and array-like reads
 * all settle through Await; the mapper receives the awaited
 * value). The await rejection closes the async iterator like any
 * other abrupt.
 * • Close-on-abrupt (node-true on every terminating path): any
 * abrupt in the loop — next() call/await, done/value getter,
 * mapper Call/Await, CreateDataPropertyOrThrow — calls the
 * record's return() via combinator_iter_close, whose outcome is
 * swallowed whole (the original abrupt rejects). Async iterators:
 * exactly once. Sync-iterable records: twice on a sync-record
 * abrupt (the wrapper's IteratorClose + fromAsync's Async-
 * IteratorClose), once on a mapper-level abrupt — node-true.
 * • Off the map, documented: node infinite-loops (rc=124) when the
 * close itself throws or returns non-object after an outer abrupt
 * (reproduced); mikro refuses the host-hanging path — the outer
 * abrupt rejects with the original error, the same observable law
 * node has on every terminating path. The 2^53 ceiling aborts to a
 * TypeError close; mikro arrays cap at 1e8 (ARRAY_MAX_LEN) → the
 * array-like path rejects with RangeError for larger lengths.
 * • The vendored test262 carries no fromAsync rows (ES2026 feature);
 * pinned by the node-byte corpus pin.
 * ─────────────────────────────────────────────────────────────── */
#define FA_MODE_ITER 0
#define FA_MODE_ARRAYLIKE 1
#define FA_PHASE_NEXT 0
#define FA_PHASE_VALUE 1
#define FA_PHASE_MAPPED 2

static int fa_spec_object(MValue v) {
    return spec_is_object(v);
}

/* absorbing typed-Get for symbol keys (asyncIterator/iterator): routes
 * through the capability-machinery reader (native 10), whose Get
 * absorbs abrupts into the unwind */
static MValue fa_get_sym(VM* vm, MValue obj, MValue symKey, int* threw) {
    return m_call_absorbing2(vm,
        m_fn_value(m_native_fn_at(vm,
            m_registry_offset(MREG_PROMISE_INTERNAL, 10))),
        obj, symKey, threw);
}

static MValue fa_box_new(VM* vm, uint32_t mode) {
    (void)vm;
    MObject* o = m_object_new();
    m_obj_set_key(o, "mode", m_number_value((double)mode));
    m_obj_set_key(o, "mapping", m_number_value(0));
    m_obj_set_key(o, "mapper", M_UNDEFINED);
    m_obj_set_key(o, "thisArg", M_UNDEFINED);
    m_obj_set_key(o, "array", M_UNDEFINED);
    m_obj_set_key(o, "k", m_number_value(0));
    m_obj_set_key(o, "length", m_number_value(0));
    m_obj_set_key(o, "arrayLike", M_UNDEFINED);
    m_obj_set_key(o, "it", M_UNDEFINED);
    m_obj_set_key(o, "nextFn", M_UNDEFINED);
    m_obj_set_key(o, "awaitPhase", m_number_value(0));
    m_obj_set_key(o, "resolve", M_UNDEFINED);
    m_obj_set_key(o, "reject", M_UNDEFINED);
    return m_obj_value(o);
}
static double fa_box_num(MObject* o, const char* k) { return m_obj_get_num(o, k); }
static MValue fa_box_get(MObject* o, const char* k) { return m_obj_get_key(o, k); }
/* CreateDataPropertyOrThrow(array, ToString(k), v) — mikro's minimal
 * cut: MArray keeps dense elements with the noExtend/idxAttrs
 * laws enforced; constructed plain objects keep named props. */
int fa_define_index(VM* vm, MValue array, double k, MValue v,
                           MValue* err) {
    if (m_is_arr(array)) {
        MArray* a = m_as_arr(array);
        uint32_t ix = (uint32_t)k;
        char ib[24];
        snprintf(ib, sizeof ib, "%u", ix);
        int isAcc = 0;
        uint8_t at = 0;
        int hasRec = 0;
        if (a->idxAttrs) {
            MValue kv = m_ptr_value(m_string_new(ib, (uint32_t)strlen(ib)));
            at = m_object_own_attrs(a->idxAttrs, kv, &isAcc);
            if (m_object_find(a->idxAttrs, kv) ||
                m_object_find_accessor(a->idxAttrs, kv))
                hasRec = 1;
        }
        if (a->noExtend) {
            if (ix >= a->len || a->items[ix] == M_HOLE) {
                *err = m_error_value(vm, "TypeError",
                    "Cannot define property, object is not extensible");
                return 0;
            }
        }
        if (hasRec && !(at & MP_CONFIGURABLE)) {
            *err = m_error_value(vm, "TypeError",
                "Cannot define property, object is not extensible");
            return 0;
        }
        m_array_set(a, ix, v);
        /* CreateDataProperty replaces the attributes wholesale (spec
         * DefineOwnProperty): a pre-existing configurable record —
         * data or accessor — becomes writable+enumerable+configurable */
        if (a->idxAttrs) {
            MValue kv2 = m_ptr_value(m_string_new(ib, (uint32_t)strlen(ib)));
            if (m_object_find(a->idxAttrs, kv2) ||
                m_object_find_accessor(a->idxAttrs, kv2)) {
                /* CreateDataProperty replaces accessor pairs with a
                 * data record — purge both shapes, re-plant W|E|C */
                m_object_delete(a->idxAttrs, kv2);
                m_object_set(a->idxAttrs, kv2, v);
                m_object_set_attrs(a->idxAttrs, kv2,
                                   MP_WRITABLE | MP_ENUMERABLE | MP_CONFIGURABLE);
            }
        }
        return 1;
    }
    if (m_is_typedarray(array)) {
        /* species results that are typed arrays : in-bounds
         * indices store with the element conversion; out-of-bounds is a
         * spec false → TypeError (Array exotic DefineOwnProperty) */
        MTypedArray* t = m_as_typedarray(array);
        if (!(k >= 0) || k != trunc(k) || k >= (double)t->length) {
            char ib[24];
            snprintf(ib, sizeof ib, "%llu", (unsigned long long)k);
            char msg[128];
            snprintf(msg, sizeof msg, "Cannot redefine property: %s", ib);
            *err = m_error_value(vm, "TypeError", msg);
            return 0;
        }
        m_ta_put(t, (uint32_t)k, m_to_number_value(vm, v));
        return 1;
    }
    if (m_is_map(array) || m_is_set(array)) {
        /* deviation #15 (docs/deviations.md): containers carry no
         * named store in this model — own-prop creation is refused
         * loudly everywhere, including here; node would mint own index
         * records (and an own length) on the container */
        *err = m_error_value(vm, "TypeError",
            m_is_set(array) ? "Cannot create properties on a Set (Mikro profile)"
                            : "Cannot create properties on a Map (Mikro profile)");
        return 0;
    }
    if (m_is_arraybuffer(array) || m_is_dataview(array) ||
        m_is_promise(array)) {
        /* ordinary-DefineOwnProperty carriers: the named store answers,
         * minting W|E|C records (CreateDataProperty purges any own
         * accessor/data record first) — node: fresh own index props
         * plus an own length */
        if (carrier_no_extend(array)) {
            char ibc[24];
            snprintf(ibc, sizeof ibc, "%llu", (unsigned long long)k);
            char msgc[160];
            snprintf(msgc, sizeof msgc,
                "Cannot define property %s, object is not extensible", ibc);
            *err = m_error_value(vm, "TypeError", msgc);
            return 0;
        }
        MObject* named = carrier_store(vm, array, 1);
        char ibc[24];
        snprintf(ibc, sizeof ibc, "%llu", (unsigned long long)k);
        MValue kvc = m_ptr_value(m_string_new(ibc, (uint32_t)strlen(ibc)));
        int isAccC = 0;
        uint8_t atC = m_object_own_attrs(named, kvc, &isAccC);
        if ((m_object_find(named, kvc) ||
             m_object_find_accessor(named, kvc)) &&
            !(atC & MP_CONFIGURABLE)) {
            char msgc[128];
            snprintf(msgc, sizeof msgc, "Cannot redefine property: %s", ibc);
            *err = m_error_value(vm, "TypeError", msgc);
            return 0;
        }
        m_object_delete(named, kvc);
        m_object_set(named, kvc, v);
        m_object_set_attrs(named, kvc,
                           MP_WRITABLE | MP_ENUMERABLE | MP_CONFIGURABLE);
        return 1;
    }
    if (m_is_obj(array)) {
        MObject* o = m_as_obj(array);
        if (!o->extensible) {
            char ib2[24];
            snprintf(ib2, sizeof ib2, "%llu", (unsigned long long)k);
            char msg2[160];
            snprintf(msg2, sizeof msg2,
                "Cannot define property %s, object is not extensible", ib2);
            *err = m_error_value(vm, "TypeError", msg2);
            return 0;
        }
        char ib[24];
        snprintf(ib, sizeof ib, "%llu", (unsigned long long)k);
        MValue kv = m_ptr_value(m_string_new(ib, (uint32_t)strlen(ib)));
        int isAcc = 0;
        uint8_t at = m_object_own_attrs(o, kv, &isAcc);
        if ((m_object_find(o, kv) || m_object_find_accessor(o, kv)) &&
            !(at & MP_CONFIGURABLE)) {
            char msg3[128];
            snprintf(msg3, sizeof msg3, "Cannot redefine property: %s", ib);
            *err = m_error_value(vm, "TypeError", msg3);
            return 0;
        }
        m_object_set(o, kv, v);
        /* CreateDataProperty replaces the attributes wholesale (spec
         * DefineOwnProperty): a pre-existing configurable record —
         * data or accessor — becomes writable+enumerable+configurable */
        m_object_set_attrs(o, kv,
                           MP_WRITABLE | MP_ENUMERABLE | MP_CONFIGURABLE);
        return 1;
    }
    if (m_is_fn(array)) {
        /* fns as fromAsync factories: canonical numeric defines are
         * ordinary records on the fnprops side-object (node: ordinary
         * define on functions — own W|E|C props) */
        MFn* f = m_as_fn(array);
        FnProp* q = fnprops_find(f);
        if (!q) q = m_fnprops_attach(vm, f);
        if (!q->props) q->props = m_object_new();
        char ib[24];
        snprintf(ib, sizeof ib, "%llu", (unsigned long long)k);
        MValue kv = m_ptr_value(m_string_new(ib, (uint32_t)strlen(ib)));
        int isAcc = 0;
        uint8_t at = m_object_own_attrs(q->props, kv, &isAcc);
        if ((m_object_find(q->props, kv) ||
             m_object_find_accessor(q->props, kv)) &&
            !(at & MP_CONFIGURABLE)) {
            char msg[128];
            snprintf(msg, sizeof msg, "Cannot redefine property: %s", ib);
            *err = m_error_value(vm, "TypeError", msg);
            return 0;
        }
        m_object_delete(q->props, kv); /* accessors purged wholesale */
        m_object_set(q->props, kv, v);
        m_object_set_attrs(q->props, kv,
                           MP_WRITABLE | MP_ENUMERABLE | MP_CONFIGURABLE);
        return 1;
    }
    /* Construct(ctor) returning a non-object ends there — the caller
     * only ever passes spec objects or fresh arrays; anything else is
     * an engine invariant failure */
    *err = m_error_value(vm, "TypeError",
        "Array.fromAsync called on incompatible target");
    return 0;
}

/* Set(A, "length", k, true) — the full OrdinarySet: an own
 * non-writable data prop blocks (TypeError), an accessor runs its
 * setter (JS user code — absorbing), inherited non-writable data
 * blocks the shadow (TypeError), a fresh slot goes writable |E|C.
 * mikro arrays: the intrinsic length already tracks k — a no-op.
 * Arrays are the one spec carrier whose own length never throws for
 * this k (define grew it to exactly k). */
/* Set(A, "length", k, true) — spec 7.4.3 AsyncFromSyncIteratorToArray.
 * Returns 1 when the combinator may settle (the Set happened, or the
 * ordinary Set failed without user code running — node's fromAsync
 * builtin implements that Set as a non-throwing internal op: it
 * settles silently). Returns 0 only when user
 * code inside a setter threw — *err carries that error and the
 * caller rejects with it (node rejects identically). */
/* Set(A, "length", k, true) — spec 7.4.3 AsyncFromSyncIteratorToArray.
 *
 * Returns 1 when the combinator may settle, 0 when *err carries an
 * error the caller must reject with. Node-true:
 * own descriptor present:
 * - data record non-writable -> TypeError (message per shape:
 * ta/array -> "of object '[object <Kind>]'", builtins/plain ->
 * "of object '#<Ctor>'", fn -> "of function '<source>'")
 * - accessor pair getter-only -> TypeError (same shape, the
 * function source inline for fns)
 * - accessor setter -> the setter runs (user code); its error
 * rejects, success settles
 * everything inherited: the Set fails without user code — node's
 * fromAsync implements the internal Set non-throwing: the promise
 * settles silently (no own slot minted, no error)
 * nothing anywhere: an own W|E|C slot is minted in the receiver's
 * home (fn -> the fnprops side-object)
 */
static void fa_own_tag(MValue self, char* buf, size_t bufLen) {
    if (m_is_typedarray(self))
        snprintf(buf, bufLen, "[object %s]",
                 m_ta_kind_name(m_as_typedarray(self)->elemKind));
    else if (m_is_arraybuffer(self)) snprintf(buf, bufLen, "#<ArrayBuffer>");
    else if (m_is_dataview(self))   snprintf(buf, bufLen, "#<DataView>");
    else if (m_is_promise(self))    snprintf(buf, bufLen, "#<Promise>");
    else if (m_is_arr(self))        snprintf(buf, bufLen, "[object Array]");
    else fa_receiver_tag(self, buf, bufLen); /* '#<Ctor>' chain walk */
}

static int fa_set_length(VM* vm, MValue array, double k,
                         MValue* err) {
    if (m_is_arr(array))
        return 1;
    MValue key = m_ptr_value(m_key_ascii("length"));
    MValue val = m_number_value(k);
    int isObj = m_is_obj(array);
    int isCarrier = m_is_typedarray(array) || m_is_arraybuffer(array) ||
                    m_is_dataview(array) || m_is_promise(array);
    int isFn = m_is_fn(array);
    if (!isObj && !isCarrier && !isFn) {
        /* spec-impossible Construct result — a catchable internal
         * TypeError, loud but never a process abort */
        *err = m_error_value(vm, "TypeError",
            "ArraySpeciesCreate construct returned a non-object receiver");
        return 0;
    }
    /* mint a fresh W|E|C slot in the receiver's home; soft-fails
     * silently when the home refuses to grow (like node) */
    #define FA_SET_LENGTH_MINT() do { \
        if (isObj) {                                                    \
            MObject* o2 = m_as_obj(array);                              \
            if (!o2->extensible) return 1;                              \
            m_object_set(o2, key, val);                                 \
        } else if (isFn) {                                              \
            FnProp* q2 = m_fnprops_attach(vm, m_as_fn(array));          \
            if (!q2->props) q2->props = m_object_new();                 \
            m_object_set(q2->props, key, val);                          \
        } else {                                                        \
            if (carrier_no_extend(array)) return 1;                     \
            MObject* st = carrier_store(vm, array, 1);                  \
            m_object_set(st, key, val);                                 \
        }                                                               \
    } while (0)

    /* — the own tier: a present descriptor governs (ordinary failure
     * is an observable rejection) — */
    MValue* ownData = NULL;
    MAccessor* ownAcc = NULL;
    MObject* ownHome = NULL;
    if (isObj) {
        MObject* o = m_as_obj(array);
        ownHome = o;
        ownData = m_object_find(o, key);
        ownAcc = ownData ? NULL : m_object_find_accessor(o, key);
    } else if (isFn) {
        FnProp* q = fnprops_find(m_as_fn(array));
        ownHome = q ? q->props : NULL;
        if (ownHome) {
            ownData = m_object_find(ownHome, key);
            ownAcc = ownData ? NULL : m_object_find_accessor(ownHome, key);
        }
    } else {
        MObject* store = carrier_store(vm, array, 0);
        if (store) {
            ownHome = store;
            ownData = m_object_find(store, key);
            ownAcc = ownData ? NULL : m_object_find_accessor(store, key);
        }
    }
    if (isFn && !ownData && !ownAcc) {
        /* no own record: the closure intrinsic's length is non-writable
         * in this model — node agrees (fn intrinsic length is
         * non-writable) */
        MString* s = m_value_string(array);
        char msg[256];
        snprintf(msg, sizeof msg,
            "Cannot assign to read only property 'length' of function '%s'",
            m_str_utf8dup(s));
        *err = m_error_value(vm, "TypeError", msg);
        return 0;
    }
    char btag[256];
    fa_own_tag(array, btag, sizeof btag);
    if (ownData) {
        int isAcc;
        uint8_t at = ownHome ? m_object_own_attrs(ownHome, key, &isAcc)
                             : 0;
        if (!(at & MP_WRITABLE)) {
            if (isFn) {
                MString* s = m_value_string(array);
                char msg[256];
                snprintf(msg, sizeof msg,
                    "Cannot assign to read only property 'length' of function '%s'",
                    m_str_utf8dup(s));
                *err = m_error_value(vm, "TypeError", msg);
                return 0;
            }
            char msg[320];
            snprintf(msg, sizeof msg,
                "Cannot assign to read only property 'length' of object '%s'",
                btag);
            *err = m_error_value(vm, "TypeError", msg);
            return 0;
        }
        *ownData = val;
        return 1;
    }
    if (ownAcc) {
        if (ownAcc->set == M_UNDEFINED) {
            if (isFn) {
                MString* s = m_value_string(array);
                char msg[320];
                snprintf(msg, sizeof msg,
                    "Cannot set property length of %s which has only a getter",
                    m_str_utf8dup(s));
                *err = m_error_value(vm, "TypeError", msg);
                return 0;
            }
            char msg[320];
            snprintf(msg, sizeof msg,
                "Cannot set property length of %s which has only a getter",
                btag);
            *err = m_error_value(vm, "TypeError", msg);
            return 0;
        }
        int threw = 0;
        MValue terr = m_call_absorbing_this1(vm, ownAcc->set, array, val, &threw);
        if (threw) { *err = terr; return 0; }
        return 1;
    }
    /* — the inherited tier: ordinary Set fails without user code
     * running anywhere — node's fromAsync settles silently (no own
     * slot minted for carrier/exotic receivers whose chains fail
     * here) — */
    int pd = 0;
    for (MValue pcur = m_next_proto_value(vm, array);
         pcur != M_NULL && pcur != M_UNDEFINED && pd < 64;
         pd++, pcur = m_next_proto_value(vm, pcur)) {
        MObject* p = NULL;
        if (m_is_fn(pcur)) {
            FnProp* q = fnprops_find(m_as_fn(pcur));
            if (!q || !q->props) continue;
            p = q->props;
        } else if (m_is_obj(pcur)) {
            p = m_as_obj(pcur);
        } else if (m_is_arr(pcur)) {
            MArray* a2 = m_as_arr(pcur);
            p = a2->named;
            if (!p) continue;
        } else if (m_is_typedarray(pcur) || m_is_arraybuffer(pcur) ||
                   m_is_dataview(pcur) || m_is_promise(pcur)) {
            p = chain_hop_named(vm, pcur); /* the carrier store; the chain closes after */
            if (!p) continue;
        } else {
            continue; /* no named space in the model — hop through */
        }
        MAccessor* inh = m_object_find_accessor(p, key);
        if (inh) {
            if (inh->set == M_UNDEFINED) return 1; /* silent */
            int threw = 0;
            MValue terr = m_call_absorbing_this1(vm, inh->set, array, val, &threw);
            if (threw) { *err = terr; return 0; }
            return 1;
        }
        MValue* slot = m_object_find(p, key);
        if (slot) {
            int ia;
            uint8_t at = m_object_own_attrs(p, key, &ia);
            if (!ia && !(at & MP_WRITABLE)) return 1; /* silent */
            FA_SET_LENGTH_MINT();
            return 1;
        }
    }
    FA_SET_LENGTH_MINT();
    return 1;
    #undef FA_SET_LENGTH_MINT
}

/* enqueue the next step as one microtask job through the internal
 * promise machinery (one FIFO job per element, like node) */
static void fa_enqueue_step(VM* vm, MObject* box) {
    MPromise* job = m_promise_new();
    MValue stepbound = m_promise_bind_this(vm,
        m_fn_value(m_native_fn_at(vm,
            m_registry_offset(MREG_FROMASYNC_INTERNAL, 0))),
        m_obj_value(box));
    m_promise_then_internal(vm, m_promise_value(job), stepbound,
                            M_UNDEFINED);
    m_promise_settle(vm, job, 1, M_UNDEFINED);
}

static void fa_finish_define(VM* vm, MObject* box, MValue v) {
    double k = fa_box_num(box, "k");
    MValue array = fa_box_get(box, "array");
    MValue err = M_UNDEFINED;
    if (!fa_define_index(vm, array, k, v, &err)) {
        if ((int)fa_box_num(box, "mode") == FA_MODE_ITER)
            combinator_iter_close(vm, fa_box_get(box, "it"));
        cap_reject_swallow(vm, fa_box_get(box, "reject"), err);
        return;
    }
    m_obj_set_key(box, "k", m_number_value(k + 1));
    fa_enqueue_step(vm, box);
}

/* the PromiseResolve(%Promise%, operand) + .then pair — the Await hop */
static void fa_await(VM* vm, MValue operand, MObject* box, uint32_t phase) {
    MValue promiseCtor = m_vm_global_at(vm, host_global_index("Promise"));
    m_obj_set_key(box, "awaitPhase", m_number_value((double)phase));
    MPromiseCap cap;
    MValue fail = M_UNDEFINED;
    if (!promise_resolve(vm, promiseCtor, operand, &cap.promise, &fail)) {
        cap_reject_swallow(vm, fa_box_get(box, "reject"), fail);
        return;
    }
    /* NB: cap.resolve here belongs to PromiseResolve's internal
     * capability — never store it on the box; the box's resolve/reject
     * are the user's fromAsync capability pair, set at bootstrap */
    MValue fv = m_promise_bind_this(vm,
        m_fn_value(m_native_fn_at(vm,
            m_registry_offset(MREG_FROMASYNC_INTERNAL, 1))),
        m_obj_value(box));
    MValue rv = m_promise_bind_this(vm,
        m_fn_value(m_native_fn_at(vm,
            m_registry_offset(MREG_FROMASYNC_INTERNAL, 2))),
        m_obj_value(box));
    m_promise_mark_handled(vm, m_as_promise(cap.promise));
    m_promise_then_internal(vm, cap.promise, fv, rv);
}

static MValue native_fa_step(VM* vm, MValue thisv, MValue* args,
                             uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_obj(thisv)) return M_UNDEFINED;
    MObject* box = m_as_obj(thisv);
    MValue reject = fa_box_get(box, "reject");
    if ((int)fa_box_num(box, "mode") == FA_MODE_ARRAYLIKE) {
        double k = fa_box_num(box, "k");
        double length = fa_box_num(box, "length");
        if (k >= length) {
            MValue array = fa_box_get(box, "array");
            MValue err = M_UNDEFINED;
            /* spec: Set(A, "length", k, true) */
            if (!fa_set_length(vm, array, k, &err)) {
                cap_reject_swallow(vm, reject, err);
                return M_UNDEFINED;
            }
            cap_settle(vm,
                       fa_box_get(box, "resolve"), reject,
                       array);
            return M_UNDEFINED;
        }
        MValue arrayLike = fa_box_get(box, "arrayLike");
        char kb[24];
        snprintf(kb, sizeof kb, "%llu", (unsigned long long)k);
        int threw = 0;
        MValue kValue = read_prop_absorbing(vm, arrayLike, kb, &threw);
        if (threw) {
            cap_reject_swallow(vm, reject, kValue);
            return M_UNDEFINED;
        }
        /* spec: kValue = ? Await(kValue) always — with mapping, the
         * mapper still receives the awaited element (the mapfn order
         * lives in fa_deliver) */
        fa_await(vm, kValue, box, FA_PHASE_VALUE);
        return M_UNDEFINED;
    }
    /* the iterator path */
    MValue it = fa_box_get(box, "it");
    if (fa_box_num(box, "k") >= 9007199254740991.0) {
        /* 2^53-1 ceiling: close with a TypeError (spec) */
        combinator_iter_close(vm, it);
        cap_reject_swallow(vm, reject,
            m_error_value(vm, "TypeError",
                "Array.fromAsync exceeded the maximum array length"));
        return M_UNDEFINED;
    }
    int threw = 0;
    MValue nextRes = m_call_absorbing_this0(vm, fa_box_get(box, "nextFn"),
                                            it, &threw);
    if (threw) {
        combinator_iter_close(vm, it);
        cap_reject_swallow(vm, reject, nextRes);
        return M_UNDEFINED;
    }
    if (!fa_spec_object(nextRes)) {
        combinator_iter_close(vm, it);
        char buf[240];
        snprintf(buf, sizeof buf,
                 "Iterator result %s is not an object",
                 m_str_utf8dup(m_inspect(vm, nextRes)));
        cap_reject_swallow(vm, reject,
                           m_error_value(vm, "TypeError", buf));
        return M_UNDEFINED;
    }
    fa_await(vm, nextRes, box, FA_PHASE_NEXT);
    return M_UNDEFINED;
}

/* deliver the (already-awaited, when the path demands it) kValue:
 * mapper present → Call + Await the result; else define directly */
static void fa_deliver(VM* vm, MObject* box, MValue v) {
    MValue reject = fa_box_get(box, "reject");
    if ((int)fa_box_num(box, "mapping")) {
        double k = fa_box_num(box, "k");
        int mthrew = 0;
        MValue mapped = m_call_absorbing_this2(vm,
            fa_box_get(box, "mapper"), fa_box_get(box, "thisArg"),
            v, m_number_value(k), &mthrew);
        if (mthrew) {
            if ((int)fa_box_num(box, "mode") == FA_MODE_ITER)
                combinator_iter_close(vm, fa_box_get(box, "it"));
            cap_reject_swallow(vm, reject, mapped);
            return;
        }
        fa_await(vm, mapped, box, FA_PHASE_MAPPED);
        return;
    }
    fa_finish_define(vm, box, v);
}

static MValue native_fa_on_value(VM* vm, MValue thisv, MValue* args,
                                 uint32_t argc) {
    if (!m_is_obj(thisv)) return M_UNDEFINED;
    MObject* box = m_as_obj(thisv);
    MValue v = argc ? args[0] : M_UNDEFINED;
    MValue reject = fa_box_get(box, "reject");
    uint32_t phase = (uint32_t)fa_box_num(box, "awaitPhase");
    if (phase == FA_PHASE_VALUE) {
        /* the (awaited) kValue — iterator and array-like paths alike */
        fa_deliver(vm, box, v);
        return M_UNDEFINED;
    }
    if (phase == FA_PHASE_MAPPED) {
        fa_finish_define(vm, box, v);
        return M_UNDEFINED;
    }
    /* FA_PHASE_NEXT: nextResult unwrapped — then the object check */
    MValue it = fa_box_get(box, "it");
    if (!fa_spec_object(v)) {
        combinator_iter_close(vm, it);
        char buf[240];
        snprintf(buf, sizeof buf,
                 "Iterator result %s is not an object",
                 m_str_utf8dup(m_inspect(vm, v)));
        cap_reject_swallow(vm, reject,
                           m_error_value(vm, "TypeError", buf));
        return M_UNDEFINED;
    }
    int threw = 0;
    MValue doneV = read_prop_absorbing(vm, v, "done", &threw);
    if (threw) {
        combinator_iter_close(vm, it);
        cap_reject_swallow(vm, reject, doneV);
        return M_UNDEFINED;
    }
    if (m_truthy(doneV)) {
        /* spec: Set(A, "length", k, true) — a failing Set closes the
         * iterator (IfAbruptCloseAsyncIterator wraps the whole tail) */
        MValue array = fa_box_get(box, "array");
        MValue err = M_UNDEFINED;
        if (!fa_set_length(vm, array, fa_box_num(box, "k"), &err)) {
            combinator_iter_close(vm, it);
            cap_reject_swallow(vm, reject, err);
            return M_UNDEFINED;
        }
        cap_settle(vm, fa_box_get(box, "resolve"), reject, array);
        return M_UNDEFINED;
    }
    threw = 0;
    MValue valueV = read_prop_absorbing(vm, v, "value", &threw);
    if (threw) {
        combinator_iter_close(vm, it);
        cap_reject_swallow(vm, reject, valueV);
        return M_UNDEFINED;
    }
    /* spec: values yielded by an async iterator are not awaited (the
     * raw value flows to the mapper/array); values yielded by the
     * wrapped sync iterator are awaited exactly once (the inner
     * PromiseResolve assimilation, carried here — mikro's wrapper
     * settles with the raw result object instead) */
    if ((int)fa_box_num(box, "syncRecord"))
        fa_await(vm, valueV, box, FA_PHASE_VALUE);
    else
        fa_deliver(vm, box, valueV);
    return M_UNDEFINED;
}

static MValue native_fa_on_abrupt(VM* vm, MValue thisv, MValue* args,
                                  uint32_t argc) {
    if (!m_is_obj(thisv)) return M_UNDEFINED;
    MObject* box = m_as_obj(thisv);
    MValue err = argc ? args[0] : M_UNDEFINED;
    MValue reject = fa_box_get(box, "reject");
    if ((int)fa_box_num(box, "mode") == FA_MODE_ITER)
        combinator_iter_close(vm, fa_box_get(box, "it"));
    cap_reject_swallow(vm, reject, err);
    return M_UNDEFINED;
}

/* the %AsyncFromSyncIterator% wrapper natives — the sync record's
 * promise-shaped face (spec CreateAsyncFromSyncIterator). The wrapper
 * object is internal-only: minted by the @@iterator arm, consumed by
 * the fromAsync machine, never observed by user code. Every failure
 * rejects with the original abrupt; the close (IteratorClose on a
 * sync abrupt) swallows its own outcome. */
static MValue native_fa_wrap_next(VM* vm, MValue thisv, MValue* args,
                                  uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_obj(thisv)) return M_UNDEFINED;
    MObject* w = m_as_obj(thisv);
    MValue syncIt = m_obj_get_key(w, "syncIt");
    MValue syncNext = m_obj_get_key(w, "syncNext");
    MValue promiseCtor = m_vm_global_at(vm, host_global_index("Promise"));
    MPromiseCap cp;
    MValue fail = M_UNDEFINED;
    if (!promise_capability(vm, promiseCtor, &cp, &fail))
        return M_UNDEFINED; /* unreachable for the intrinsic ctor */
    int threw = 0;
    MValue r = m_call_absorbing_this0(vm, syncNext, syncIt, &threw);
    if (threw) {
        combinator_iter_close(vm, syncIt);
        cap_reject_swallow(vm, cp.reject, r);
        return cp.promise;
    }
    if (!fa_spec_object(r)) {
        combinator_iter_close(vm, syncIt);
        char buf[240];
        snprintf(buf, sizeof buf, "Iterator result %s is not an object",
                 m_str_utf8dup(m_inspect(vm, r)));
        cap_reject_swallow(vm, cp.reject,
                           m_error_value(vm, "TypeError", buf));
        return cp.promise;
    }
    threw = 0;
    MValue doneV = read_prop_absorbing(vm, r, "done", &threw);
    if (threw) {
        combinator_iter_close(vm, syncIt);
        cap_reject_swallow(vm, cp.reject, doneV);
        return cp.promise;
    }
    int threw2 = 0;
    MValue valueV = read_prop_absorbing(vm, r, "value", &threw2);
    if (threw2) {
        combinator_iter_close(vm, syncIt);
        cap_reject_swallow(vm, cp.reject, valueV);
        return cp.promise;
    }
    /* CreateIteratorResultObject: a fresh plain {value, done} —
     * fromAsync's machine sees only plain props */
    MObject* fr = m_object_new();
    m_object_set(fr, m_ptr_value(m_key_ascii("value")), valueV);
    m_object_set(fr, m_ptr_value(m_key_ascii("done")), doneV);
    cap_settle(vm, cp.resolve, cp.reject, m_obj_value(fr));
    return cp.promise;
}

/* return(value): the sync record's return — a zero-argument call
 * (V8's close call law, probed). Absent sync return → resolve with a
 * fresh {value, done: true} (the IteratorReturn-undefined arm). The
 * outcome is swallowed by fromAsync's AsyncIteratorClose wholesale;
 * the sync return() call (and its count) is the observable law. */
static MValue native_fa_wrap_return(VM* vm, MValue thisv, MValue* args,
                                    uint32_t argc) {
    if (!m_is_obj(thisv)) return M_UNDEFINED;
    MObject* w = m_as_obj(thisv);
    MValue syncIt = m_obj_get_key(w, "syncIt");
    MValue v = (argc >= 1 && args) ? args[0] : M_UNDEFINED;
    MValue promiseCtor = m_vm_global_at(vm, host_global_index("Promise"));
    MPromiseCap cp;
    MValue fail = M_UNDEFINED;
    if (!promise_capability(vm, promiseCtor, &cp, &fail))
        return M_UNDEFINED; /* unreachable for the intrinsic ctor */
    MValue syncReturn = get_prop_key(vm, syncIt,
        m_ptr_value(m_key_ascii("return")));
    if (!m_is_fn(syncReturn)) {
        MObject* fr = m_object_new();
        m_object_set(fr, m_ptr_value(m_key_ascii("value")), v);
        m_object_set(fr, m_ptr_value(m_key_ascii("done")), M_TRUE);
        cap_settle(vm, cp.resolve, cp.reject, m_obj_value(fr));
        return cp.promise;
    }
    int threw = 0;
    MValue r = m_call_absorbing_this0(vm, syncReturn, syncIt, &threw);
    if (threw) { cap_reject_swallow(vm, cp.reject, r); return cp.promise; }
    if (!fa_spec_object(r)) {
        cap_reject_swallow(vm, cp.reject,
            m_error_value(vm, "TypeError",
                          "Iterator result is not an object"));
        return cp.promise;
    }
    threw = 0;
    MValue doneV = read_prop_absorbing(vm, r, "done", &threw);
    if (threw) { cap_reject_swallow(vm, cp.reject, doneV); return cp.promise; }
    MValue valueV = read_prop_absorbing(vm, r, "value", &threw);
    if (threw) { cap_reject_swallow(vm, cp.reject, valueV); return cp.promise; }
    MObject* fr = m_object_new();
    m_object_set(fr, m_ptr_value(m_key_ascii("value")), valueV);
    m_object_set(fr, m_ptr_value(m_key_ascii("done")), doneV);
    cap_settle(vm, cp.resolve, cp.reject, m_obj_value(fr));
    return cp.promise;
}

/* the well-known symbol identity, fished out of the Symbol global's
 * props registry (the boot mints them there under string keys) */
MValue fa_wellknown(VM* vm, const char* name) {
    int gi = host_global_index("Symbol");
    MValue gv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
    if (!m_is_fn(gv)) return M_UNDEFINED;
    FnProp* fp = fnprops_find(m_as_fn(gv));
    if (!fp || !fp->props) return M_UNDEFINED;
    MValue* skv = m_object_find(fp->props,
                                m_ptr_value(m_string_ascii(name)));
    return (skv && m_is_sym(*skv)) ? *skv : M_UNDEFINED;
}

static MValue native_array_from_async(VM* vm, MValue thisv, MValue* args,
                                      uint32_t argc) {
    /* every failure rejects — Array.fromAsync is an async function */
    MValue promiseCtor = m_vm_global_at(vm, host_global_index("Promise"));
    MPromiseCap cap;
    MValue fail = M_UNDEFINED;
    if (!promise_capability(vm, promiseCtor, &cap, &fail)) {
        (void)fail;
        return M_UNDEFINED; /* unreachable for the intrinsic ctor */
    }
    MValue boxV = fa_box_new(vm, FA_MODE_ITER);
    MObject* box = m_as_obj(boxV);
    m_obj_set_key(box, "resolve", cap.resolve);
    m_obj_set_key(box, "reject", cap.reject);
    MValue mapper = argc >= 2 ? args[1] : M_UNDEFINED;
    if (mapper != M_UNDEFINED) {
        if (!m_is_fn(mapper)) {
            cap_reject_swallow(vm, cap.reject,
                m_error_value(vm, "TypeError", "mapper is not a function"));
            return cap.promise;
        }
        m_obj_set_key(box, "mapping", m_number_value(1));
        m_obj_set_key(box, "mapper", mapper);
        m_obj_set_key(box, "thisArg", argc >= 3 ? args[2] : M_UNDEFINED);
    }
    MValue items = argc >= 1 ? args[0] : M_UNDEFINED;
    if (items == M_UNDEFINED || items == M_NULL) {
        cap_reject_swallow(vm, cap.reject,
            m_error_value(vm, "TypeError",
                "Cannot convert undefined or null to object"));
        return cap.promise;
    }
    /* GetMethod/ToObject: primitives box and walk the wrapper's chain */
    if (!spec_is_object(items))
        items = m_box_primitive(vm, items);
    MValue symAsync = fa_wellknown(vm, "asyncIterator");
    MValue symIter = fa_wellknown(vm, "iterator");
    int threw = 0;
    MValue asyncM = fa_get_sym(vm, items, symAsync, &threw);
    if (threw) {
        cap_reject_swallow(vm, cap.reject, asyncM);
        return cap.promise;
    }
    MValue syncM = M_UNDEFINED;
    if (asyncM == M_UNDEFINED) {
        syncM = fa_get_sym(vm, items, symIter, &threw);
        if (threw) {
            cap_reject_swallow(vm, cap.reject, syncM);
            return cap.promise;
        }
    }
    MValue iteratorMethod = asyncM != M_UNDEFINED ? asyncM : syncM;
    MValue ctor = thisv;

    if (iteratorMethod == M_UNDEFINED) {
        /* the array-like branch: LengthOfArrayLike = ToLength(
         * ToNumber(Get(items, "length"))) */
        threw = 0;
        MValue lv = read_prop_absorbing(vm, items, "length", &threw);
        if (threw) {
            cap_reject_swallow(vm, cap.reject, lv);
            return cap.promise;
        }
        double length = arrlike_clamp_len(m_to_number_value(vm, lv));
        if (length > (double)ARRAY_MAX_LEN) {
            cap_reject_swallow(vm, cap.reject,
                m_error_value(vm, "RangeError", "Invalid array length"));
            return cap.promise;
        }
        m_obj_set_key(box, "mode", m_number_value((double)FA_MODE_ARRAYLIKE));
        m_obj_set_key(box, "arrayLike", items);
        m_obj_set_key(box, "length", m_number_value(length));
        if (m_is_constructor(vm, ctor)) {
            MValue lenk = m_number_value(length);
            threw = 0;
            MValue arr = m_construct_absorbing(vm, ctor, &lenk, 1, &threw);
            if (threw) {
                cap_reject_swallow(vm, cap.reject, arr);
                return cap.promise;
            }
            m_obj_set_key(box, "array", arr);
        } else {
            MArray* fresh = m_array_new();
            if (length > 0) m_array_resize(fresh, (uint32_t)length);
            m_obj_set_key(box, "array", m_arr_value(fresh));
        }
        /* spec: the first step runs synchronously (the first raw
         * next() call happens before the argument list finishes the
         * fromAsync call — the add-to-empty rows pin it) */
        native_fa_step(vm, m_obj_value(box), NULL, 0);
        return cap.promise;
    }
    /* the iterator branch */
    if (!m_is_fn(iteratorMethod)) {
        cap_reject_swallow(vm, cap.reject,
            m_error_value(vm, "TypeError",
                "iterator is not a function"));
        return cap.promise;
    }
    threw = 0;
    MValue it = m_call_absorbing_this0(vm, iteratorMethod, items, &threw);
    if (threw) {
        cap_reject_swallow(vm, cap.reject, it);
        return cap.promise;
    }
    if (!fa_spec_object(it)) {
        cap_reject_swallow(vm, cap.reject,
            m_error_value(vm, "TypeError", "iterator is not an object"));
        return cap.promise;
    }
    int isSyncRecord = (asyncM == M_UNDEFINED);
    /* the value-await law rides this flag: sync-wrapped records await
     * the yielded value once; async records never do */
    m_obj_set_key(box, "syncRecord", m_number_value(isSyncRecord ? 1 : 0));
    MValue nextFn;
    if (isSyncRecord) {
        /* wrap the sync record as the %AsyncFromSyncIterator%
         * synthetic object — plain props, internal-only */
        threw = 0;
        MValue syncNext = read_prop_absorbing(vm, it, "next", &threw);
        if (threw) {
            cap_reject_swallow(vm, cap.reject, syncNext);
            return cap.promise;
        }
        if (!m_is_fn(syncNext)) {
            cap_reject_swallow(vm, cap.reject,
                m_error_value(vm, "TypeError",
                    "iterator next is not callable"));
            return cap.promise;
        }
        MValue wrapper = m_obj_value(m_object_new());
        MObject* w = m_as_obj(wrapper);
        m_obj_set_key(w, "syncIt", it);
        m_obj_set_key(w, "syncNext", syncNext);
        MValue bn = m_promise_bind_this(vm,
            m_fn_value(m_native_fn_at(vm,
                m_registry_offset(MREG_FROMASYNC_INTERNAL, 3))),
            wrapper);
        MValue br = m_promise_bind_this(vm,
            m_fn_value(m_native_fn_at(vm,
                m_registry_offset(MREG_FROMASYNC_INTERNAL, 4))),
            wrapper);
        m_obj_set_key(w, "next", bn);
        m_obj_set_key(w, "return", br);
        it = wrapper;
        nextFn = bn;
    } else {
        threw = 0;
        nextFn = read_prop_absorbing(vm, it, "next", &threw);
        if (threw) {
            cap_reject_swallow(vm, cap.reject, nextFn);
            return cap.promise;
        }
        if (!m_is_fn(nextFn)) {
            cap_reject_swallow(vm, cap.reject,
                m_error_value(vm, "TypeError",
                    "iterator next is not callable"));
            return cap.promise;
        }
    }
    m_obj_set_key(box, "it", it);
    m_obj_set_key(box, "nextFn", nextFn);
    if (m_is_constructor(vm, ctor)) {
        threw = 0;
        MValue arr = m_construct_absorbing(vm, ctor, NULL, 0, &threw);
        if (threw) {
            cap_reject_swallow(vm, cap.reject, arr);
            return cap.promise;
        }
        m_obj_set_key(box, "array", arr);
    } else {
        m_obj_set_key(box, "array", m_arr_value(m_array_new()));
    }
    /* the first step runs synchronously — see the array-like note */
    native_fa_step(vm, m_obj_value(box), NULL, 0);
    return cap.promise;
}

const MNativeEntry* m_fromasync_internal_natives(uint32_t* count) {
    static const MNativeEntry kFromAsyncInternalNatives[] = {
        {"faStep", native_fa_step},
        {"faValue", native_fa_on_value},
        {"faAbrupt", native_fa_on_abrupt},
        {"faWrapNext", native_fa_wrap_next},
        {"faWrapReturn", native_fa_wrap_return},
    };
    *count = sizeof kFromAsyncInternalNatives /
             sizeof kFromAsyncInternalNatives[0];
    return kFromAsyncInternalNatives;
}


static const MNativeEntry kArrayStatics[] = {
    {"isArray", native_array_isArray},
    {"from", native_array_from},
    {"fromAsync", native_array_from_async},
    {"of", native_array_of},
};

const MNativeEntry* m_array_statics(uint32_t* count) {
    *count = sizeof kArrayStatics / sizeof kArrayStatics[0];
    return kArrayStatics;
}

