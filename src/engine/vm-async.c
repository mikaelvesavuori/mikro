/*
 * vm-async.c — the suspension/generator/async-drive machinery.
 *
 * Split from vm.c; the corpus byte-diff pins behavior. Everything here
 * extends the generator tier: the capture/resume machinery for
 * async bodies, the multi-frame generator capture, the request-FIFO
 * async-generator drive, and the shared m_gen_* faces the natives
 * call. The interpreter core (exec, calls, the property protocol, the
 * exception unwind) stays in vm.c.
 *
 * Shares Frame/MHandler/MCheckpoint/MSuspend/MGenerator with vm.c
 * through vm-internal.h; the public engine surface stays in vm.h.
 */
#include "vm-internal.h"
#include "compile.h" /* FnDef (the upvalue-name table) */
#include "gc.h" /* gc_mark_v / gc_alloc / GC_GEN */
#include "object.h" /* struct MPromise, m_promise_*, array/object faces */

/* vm.c (and gc.c) route the fn tag's private struct through this —
 * natives skip it, closures double their GcNode header as it */
extern void m_gc_mark_fn_payload(void* payload);

/* file-local forwards — segM (m_suspend_resume) runs before these in
 * the file; the definitions sit with the drive block */
static int ag_req_pop(struct MGenerator* g, MPromise** outP, int* outKind,
                      MValue* outV);
static MValue gen_resume(VM* vm, struct MGenerator* g, MSuspend* s,
                         int mode, MValue v, uint32_t sp0);

void m_suspend_mark(struct MSuspend* s) {
    for (uint32_t i = 0; i < s->nslots; i++) gc_mark_v(s->slots[i]);
    gc_mark_v(s->frame.asyncPromise);
    gc_mark_v(s->frame.genNode);
    /* the multi-frame capture: every saved frame's register-set values */
    for (uint32_t i = 0; i < s->nframes; i++) {
        gc_mark_v(s->frames[i].asyncPromise);
        gc_mark_v(s->frames[i].genNode);
        gc_mark_v(s->frames[i].retThis);
        if (s->frames[i].retFn) m_gc_mark_fn_payload(s->frames[i].retFn);
    }
    gc_mark_v(s->thisVal);
    if (s->thisCell) gc_mark_any(s->thisCell);
    if (s->fn) m_gc_mark_fn_payload(s->fn);
    for (uint32_t i = 0; i < s->nup; i++) gc_mark_any(s->upCell[i]);
}

/* copy the live frame's resume state out; the caller then returns the
 * async promise through OP_RETURN's bookkeeping (see OP_AWAIT) */
MSuspend* suspend_capture(VM* vm, uint32_t resumePc) {
    Frame* f = &vm->frames[vm->fcount - 1];
    MSuspend* s = malloc(sizeof *s);
    if (!s) m_fatal("out of memory");
    s->frame = *f;
    s->unit = vm->unit;
    s->fn = vm->fn;
    s->thisVal = vm->thisVal;
    s->thisCell = f->thisCell;
    s->resumePc = resumePc;
    s->frames = NULL;    /* the async shape: single-frame (  parity) */
    s->nframes = 0;
    s->winBase = f->localsBase;
    s->handlerBase = f->handlerEntry;
    s->thunkPc = 0;
    s->fresh = 0;
    s->swallow = 0;
    s->yieldDrain = 0;
    s->nslots = vm->sp - f->localsBase;
    s->slots = malloc(sizeof(MValue) * (s->nslots ? s->nslots : 1));
    if (!s->slots) m_fatal("out of memory");
    memcpy(s->slots, &vm->stack[f->localsBase],
           sizeof(MValue) * s->nslots);
    s->nhandlers = nHandlers - f->handlerEntry;
    s->handlers = malloc(sizeof(MHandler) * (s->nhandlers ? s->nhandlers : 1));
    if (!s->handlers) m_fatal("out of memory");
    for (uint32_t i = 0; i < s->nhandlers; i++) {
        MHandler h = sHandlers[f->handlerEntry + i];
        h.frameIdx -= (vm->fcount - 1); /* relative to the suspended frame */
        h.sp -= f->localsBase;          /* relative to the window          */
        s->handlers[i] = h;
    }
    /* the cells over the window: remember them, then close (the frame is
       "returning"; the continuation's slots will be a fresh location) */
    uint32_t nup = 0;
    for (MUpvalue* u = vm->openUpvalues; u; u = u->next)
        if (u->abs >= f->localsBase && u->abs < vm->sp) nup++;
    s->nup = nup;
    s->upOff = malloc(sizeof(uint32_t) * (nup ? nup : 1));
    s->upCell = malloc(sizeof(MUpvalue*) * (nup ? nup : 1));
    if (!s->upOff || !s->upCell) m_fatal("out of memory");
    uint32_t k = 0;
    for (MUpvalue* u = vm->openUpvalues; u; u = u->next)
        if (u->abs >= f->localsBase && u->abs < vm->sp) {
            s->upOff[k] = u->abs - f->localsBase;
            s->upCell[k] = u;
            k++;
        }
    close_upvalues(vm, f->localsBase);
    return s;
}

void gen_spans_mark_done(VM* vm, uint32_t floor) {
    for (uint32_t i = floor; i < vm->fcount; i++) {
        Frame* fr = &vm->frames[i];
        if (fr->genNode == M_UNDEFINED) continue;
        MGenerator* g = (MGenerator*)m_as_ptr(fr->genNode);
        if (g->isAsync) continue;
        g->done = 1;
        g->state = M_GEN_DONE;
        g->driving = 0;
    }
}

void m_suspend_resume(struct VM* vm, struct MSuspend* s, uint8_t state,
                      MValue value) {
    if (s->frames) {
        /* an async generator's await parked a multi-frame
         * capture. The generator node rides the floor's saved genNode
         * (every frame in the window carries it); the resume mirrors the
         * drive's splice — the floor re-arms at the current context —
         * and the value injects at the await landing (or throws into
         * the parked frames' handlers when the await rejected). The
         * reaction runner discards the exec result: the self-contained
         * yield/return arms settle whoever waits next. */
        MGenerator* g = (MGenerator*)m_as_ptr(s->frames[0].genNode);
        if (!g)
            m_fatal("corrupt asyncgen capture: no node on the floor");
        uint32_t b0 = vm->sp;
        int rmode = state == 1 ? M_GEN_NEXT : M_GEN_THROW;
        MValue rvalue = value;
        if (s->yieldDrain && state == 1) {
            /* — the completion half of AsyncGeneratorYield:
             * the operand-await settled. 1) CompleteStep: the HEAD
             * request (g->curReq, the wave the yield belongs to)
             * settles with the awaited value, done:false. 2)
             * UnwrapYieldResumption: a queued request continues the
             * body synchronously in this job with its completion —
             * next injects its arg at the landing pc, throw throws at
             * the landing, ret enters the return thunk; an empty
             * queue re-parks as suspended-yield (gen_adrive resumes
             * the next arrival there). The throw rail skips this: an
             * await rejection is delivered as a throw at the yield
             * landing and the head request settles by the body's own
             * abrupt completion (the async conversion) */
            MValue head = g->curReq;
            if (head != M_UNDEFINED) {
                g->curReq = M_UNDEFINED;
                if (m_is_promise(value)) {
                    /* paranoia: an awaited thenable never stays a
                     * promise here (the await unwraps) — keep the
                     * adoption rail instead of settling with a raw
                     * promise object as the boxed value */
                    ag_resolve_req(vm, m_as_promise(head), value, 0);
                } else {
                    /* spec CompleteStep settles the capability
                     * directly — the head's reactions enqueue now,
                     * before the body continues (before any queued
                     * request's rejection machinery can race ahead). */
                    m_promise_settle(vm, m_as_promise(head), 1,
                                     m_gen_result(value, 0));
                }
            }
            MPromise* qp = NULL;
            int qk = 0;
            MValue qa = M_UNDEFINED;
            if (ag_req_pop(g, &qp, &qk, &qa)) {
                g->curReq = m_promise_value(qp);
                rmode = qk;
                rvalue = qa;
            } else {
                g->state = M_GEN_YIELD;
                g->sus = s; /* park at the landing as suspended-yield */
                g->driving = 0;
                return; /* s stays owned by the node */
            }
        }
        gen_resume(vm, g, s, rmode, rvalue, b0);
        vm->sp = b0; /* drop the window; the boundary return restored regs */
        return;
    }
    uint32_t base = vm->sp;
    if (vm->fcount >= FRAMES_MAX)
        m_fatal("call stack overflow: too deep (profile bound)");
    uint32_t idx = vm->fcount;
    for (uint32_t i = 0; i < s->nslots; i++) push(vm, s->slots[i]);
    for (uint32_t i = 0; i < s->nup; i++) {
        MUpvalue* u = s->upCell[i];
        u->abs = base + s->upOff[i];
        u->open = 1;
        u->next = vm->openUpvalues;
        vm->openUpvalues = u;
        /* publish the closed value into the rebased slot — else every
         * closure write that landed while this continuation was
         * parked is discarded (the verbatim slot copy holds the
         * suspension-time value, not the cell's live binding) */
        vm->stack[u->abs] = u->val;
    }
    Frame* f = &vm->frames[idx];
    *f = s->frame;
    f->isConstruct = 0;
    f->isSuperCall = 0;
    f->superRebind = 0;
    f->retPc = CALL_BOUNDARY;
    f->retUnit = vm->unit;
    f->retBase = vm->base;
    f->retFn = vm->fn;
    f->retThis = vm->thisVal;
    f->retSp = base;
    f->handlerEntry = nHandlers;
    f->localsBase = base;
    if (nHandlers + s->nhandlers > HANDLERS_MAX)
        m_fatal("too many nested handlers (profile bound)");
    for (uint32_t i = 0; i < s->nhandlers; i++) {
        MHandler h = s->handlers[i];
        h.frameIdx += idx;
        h.sp += base;
        sHandlers[nHandlers++] = h;
    }
    vm->fcount = idx + 1;
    vm->unit = s->unit;
    vm->base = base;
    vm->fn = s->fn;
    vm->thisVal = s->thisVal;
    uint32_t resumePc = s->resumePc;
    uint8_t wasEntry = s->frame.isEntry; /* capture before the frees */
    uint8_t swallow = s->swallow;
    free(s->slots);
    free(s->handlers);
    free(s->upOff);
    free(s->upCell);
    free(s);
    if (wasEntry) vm->inTopContinuation = 1; /* OP_HALT takes the short path */
    if (state == 1 || swallow) {
        /* state == 1: fulfillment. swallow: the async
         * IteratorClose on a throw completion folds a rejected
         * return()-promise into the sentinel instead of throwing at the
         * await landing — the pending completion stands */
        push(vm, swallow ? M_ITER_DONE : value);
        exec_impl_at(vm, idx, resumePc, 0, M_UNDEFINED);
    } else {
        exec_impl_at(vm, idx, resumePc, 1, value);
    }
    if (wasEntry) vm->inTopContinuation = 0;
    vm->sp = base; /* drop the window; the boundary return restored regs */
}

/* ————————————————————————————————————————————————————————
 * generators 
 *
 * One GC node per generator instance; the JS face is a plain object
 * whose hidden \x01gn slot carries it and whose proto is the shared
 * Generator prototype (next/return/throw/@@iterator/toStringTag). The
 * body runs only from the driver (m_gen_drive, called by the
 * MREG_GEN_METHODS natives): it either starts a fresh floor frame or
 * resumes a parked window; OP_YIELD/OP_YIELD_STAR hand control back
 * through the yield boundary — OP_AWAIT's data shape minus the promise.
 * A yield may fire above the floor (a finally wrapper, called from the
 * flush the yield's thunk runs, may itself yield — the ret-fin law), so
 * the capture spans every frame and the whole window [winBase, sp).
 * ———————————————————————————————————————————————————————— */


void trace_gen(void* self) {
    MGenerator* g = (MGenerator*)self;
    gc_mark_v(g->fn);
    gc_mark_v(g->thisVal);
    gc_mark_v(g->args);
    gc_mark_v(g->delegate);
    gc_mark_v(g->delegateNext);
    gc_mark_v(g->passThrough);
    gc_mark_v(g->reqs);
    gc_mark_v(g->curReq);
    if (g->sus) m_suspend_mark(g->sus);
}

/* free an MSuspend — the gen captures are driver-owned the way the
 * promise reactions own the async ones (nothing else points at them) */
void suspend_free(MSuspend* s) {
    free(s->slots);
    free(s->handlers);
    free(s->upOff);
    free(s->upCell);
    free(s->frames);
    free(s);
}

/* the multi-frame capture: the window starts at the generator's floor
 * (its body frame); every frame [floor, fcount) is saved verbatim with
 *localsBase/retSp/handlerEntry/genFloor rebased to offsets, and every
 * cell over the window is recorded then closed — the async capture,
 * generalized to a frame range. Runs inside the leaf exec; nothing here
 * may disturb the flow (which the caller's boundary return owns). */
const char* fn_up_name(VM* vm, MFn* fn, uint32_t i) {
    if (is_native_call(fn)) return "<native>";
    FnDef* def = &vm->root->functions[fn->idx];
    if (i >= def->nUp) return "<upvalue>";
    return def->up[i].name ? def->up[i].name : "<upvalue>";
}

MSuspend* gen_capture(VM* vm, uint32_t floor, uint32_t resumePc,
                              uint32_t thunkPc) {
    Frame* fl = &vm->frames[floor];
    MSuspend* s = malloc(sizeof *s);
    if (!s) m_fatal("out of memory");
    s->frame = *fl;
    s->unit = vm->unit;
    s->fn = vm->fn;
    s->thisVal = vm->thisVal;
    s->thisCell = fl->thisCell;
    s->resumePc = resumePc;
    s->winBase = fl->localsBase;
    s->handlerBase = fl->handlerEntry;
    s->thunkPc = thunkPc;
    s->fresh = 0;
    s->swallow = 0;
    s->yieldDrain = 0;
    s->nslots = vm->sp - fl->localsBase;
    s->slots = malloc(sizeof(MValue) * (s->nslots ? s->nslots : 1));
    if (!s->slots) m_fatal("out of memory");
    memcpy(s->slots, &vm->stack[fl->localsBase],
           sizeof(MValue) * s->nslots);
    s->nhandlers = nHandlers - fl->handlerEntry;
    s->handlers = malloc(sizeof(MHandler) * (s->nhandlers ? s->nhandlers : 1));
    if (!s->handlers) m_fatal("out of memory");
    for (uint32_t i = 0; i < s->nhandlers; i++) {
        MHandler h = sHandlers[fl->handlerEntry + i];
        h.frameIdx -= floor;        /* relative to the floor frame       */
        h.sp -= fl->localsBase;     /* relative to the window            */
        s->handlers[i] = h;
    }
    uint32_t nup = 0;
    for (MUpvalue* u = vm->openUpvalues; u; u = u->next)
        if (u->abs >= fl->localsBase && u->abs < vm->sp) nup++;
    s->nup = nup;
    s->upOff = malloc(sizeof(uint32_t) * (nup ? nup : 1));
    s->upCell = malloc(sizeof(MUpvalue*) * (nup ? nup : 1));
    if (!s->upOff || !s->upCell) m_fatal("out of memory");
    uint32_t k = 0;
    for (MUpvalue* u = vm->openUpvalues; u; u = u->next)
        if (u->abs >= fl->localsBase && u->abs < vm->sp) {
            s->upOff[k] = u->abs - fl->localsBase;
            s->upCell[k] = u;
            k++;
        }
    close_upvalues(vm, fl->localsBase);
    s->nframes = vm->fcount - floor;
    s->frames = malloc(sizeof(Frame) * (s->nframes ? s->nframes : 1));
    if (!s->frames) m_fatal("out of memory");
    for (uint32_t i = 0; i < s->nframes; i++) {
        Frame cf = vm->frames[floor + i];
        cf.localsBase -= fl->localsBase;
        cf.retSp -= fl->localsBase;
        cf.retBase -= fl->localsBase; /* the caller's base: absolute */
        cf.handlerEntry -= fl->handlerEntry;
        cf.genFloor -= floor;
        s->frames[i] = cf;
    }
    return s;
}

/* the face-object helpers (object.c's natives drive through these) */
int m_gen_is_async(struct MGenerator* g) { return g ? g->isAsync : 0; }

struct MGenerator* m_gen_node_of(MValue face) {
    if (!m_is_obj(face)) return NULL;
    char kb[3] = { (char)0x01, 'g', 'n' };
    MValue n = m_object_get(m_as_obj(face),
                             m_ptr_value(m_string_new(kb, 3)));
    if (!m_is_ptr(n)) return NULL;
    return (struct MGenerator*)m_as_ptr(n);
}

MValue m_gen_new(struct VM* vm, MValue fnv, MValue thisv, MValue args,
                  int isAsync) {
    MGenerator* g = gc_alloc(GC_GEN, sizeof(MGenerator));
    /* init every field, never the head: gc_alloc owns the GcNode
     * bytes — a whole-struct memset would zero type+link, and the
     * tracer classifies on type */
    g->fn = fnv;
    g->thisVal = thisv;
    g->args = args;
    g->sus = NULL;
    g->delegate = M_UNDEFINED;
    g->delegateNext = M_UNDEFINED;
    g->passThrough = M_UNDEFINED;
    g->state = M_GEN_FRESH;
    g->done = 0;
    g->reqs = M_UNDEFINED; /* lazily built on the first async request */
    g->curReq = M_UNDEFINED;
    g->driving = 0;
    g->isAsync = (uint8_t)isAsync;
    g->pad = 0;
    MObject* face = m_object_new();
    char kb[3] = { (char)0x01, 'g', 'n' };
    m_object_set(face, m_ptr_value(m_string_new(kb, 3)), m_ptr_value(g));
    /* the flavor picks the prototype: the face chains to its generator
     * fn's per-fn .prototype object (node-true: getPrototypeOf(g()) ===
     * genFn.prototype, and that object chains to the one shared proto
     * carrying the spec methods and the own @@toStringTag) — the per-fn
     * link is what makes genFn.prototype carry constructor identity and
     * what an own redefinition of the tag shadows */
    {
        MFn* gf = m_as_fn(fnv);
        /* GetPrototypeFromConstructor (see the call-path site above) */
        PlainProto* ppRec = plain_proto_find(gf);
        MValue pp = (ppRec && ppRec->assigned)
                        ? ppRec->value : plain_proto_value(vm, gf);
        if (m_is_obj(pp)) face->proto = m_as_obj(pp);
        else if (m_is_fn(pp)) mint_proto_link(vm, face, pp);
        else face->proto = isAsync ? vm->agenProto : vm->genProto;
    }
    return m_obj_value(face);
}

/* {value, done} — same shape as object.c's iterator results: both props
 * enumerable, value first */
MValue m_gen_result(MValue value, int done) {
    MObject* r = m_object_new();
    r->proto = m_object_proto_object();
    m_object_set(r, m_ptr_value(m_string_new("value", 5)), value);
    m_object_set(r, m_ptr_value(m_string_new("done", 4)),
                 done ? M_TRUE : M_FALSE);
    return m_obj_value(r);
}

/* a drive completion: after the exec level returns, the node tells the
 * tale — sus != null means a yield/delegation handoff landed and the
 * run parked; otherwise the body ran to its OP_RETURN: DONE */
static MValue gen_completion(VM* vm, MGenerator* g, MValue out, uint32_t sp0) {
    vm->sp = sp0;
    if (g->sus) {
        if (g->passThrough != M_UNDEFINED) {
            MValue r = g->passThrough; /* the delegate's own result —
                                          node hands it out with identity */
            g->passThrough = M_UNDEFINED;
            return r;
        }
        return m_gen_result(out, 0); /* parked at a yield       */
    }
    g->done = 1;
    g->state = M_GEN_DONE;
    return m_gen_result(out, 1);
}

/* restore a parked window at the current stack top and drive — the
 * multi-frame sibling of m_suspend_resume. Modes: next pushes v at
 * resumePc; throw throws v at the landing (the body's own try/catch
 * sees it — the fwdthrow/throw laws); ret enters the yield's return-
 * completion thunk with v parked on the stack (the finallys flush in
 * the body's own frames, then OP_RETURN; a finally that yields re-parks
 * the whole chain — the ret-fin law). */
static MValue gen_resume(VM* vm, MGenerator* g, MSuspend* s, int mode,
                         MValue v, uint32_t sp0) {
    uint32_t base = vm->sp;
    uint32_t floor = vm->fcount;
    if (g->isAsync && g->curReq != M_UNDEFINED)
        s->frames[0].asyncPromise = g->curReq; /* the new head request:
            the captured copy still names the request that settled  */
    if (floor + s->nframes >= FRAMES_MAX)
        m_fatal("call stack overflow: too deep (profile bound)");
    for (uint32_t i = 0; i < s->nslots; i++) push(vm, s->slots[i]);
    for (uint32_t i = 0; i < s->nup; i++) {
        MUpvalue* u = s->upCell[i];
        u->abs = base + s->upOff[i];
        u->open = 1;
        u->next = vm->openUpvalues;
        vm->openUpvalues = u;
        /* publish the closed value into the rebased slot — else every
         * closure write that landed while this continuation was
         * parked is discarded (the verbatim slot copy holds the
         * suspension-time value, not the cell's live binding) */
        vm->stack[u->abs] = u->val;
    }
    uint32_t hBase = nHandlers;
    if (hBase + s->nhandlers > HANDLERS_MAX)
        m_fatal("too many nested handlers (profile bound)");
    for (uint32_t i = 0; i < s->nhandlers; i++) {
        MHandler h = s->handlers[i];
        sHandlers[nHandlers++] = (MHandler){h.frameIdx + floor,
                                            h.sp + base, h.pc};
    }
    for (uint32_t i = 0; i < s->nframes; i++) {
        Frame cf = s->frames[i];
        cf.localsBase += base;
        cf.retSp += base;
        cf.retBase += base;
        cf.handlerEntry += hBase;
        cf.genFloor += floor;
        cf.genNode = m_ptr_value(g);
        s->frames[i] = cf;
    }
    /* the floor's ret* re-point at the driver context (the native's
     * caller): the yield handoff and the body's plain OP_RETURN both
     * unwind to exactly here */
    {
        Frame* f0 = &s->frames[0];
        f0->retPc = YIELD_BOUNDARY;
        f0->retUnit = vm->unit;
        f0->retBase = vm->base;
        f0->retFn = vm->fn;
        f0->retThis = vm->thisVal;
        f0->retSp = sp0;
        f0->isConstruct = 0;
        f0->isSuperCall = 0;
        f0->superRebind = 0;
    }
    for (uint32_t i = 0; i < s->nframes; i++)
        vm->frames[floor + i] = s->frames[i];
    vm->fcount = floor + s->nframes;
    /* the live registers are the top frame's */
    vm->unit = s->unit;
    vm->fn = s->fn;
    vm->thisVal = s->thisVal;
    vm->base = vm->frames[floor + s->nframes - 1].localsBase;
    uint32_t rpc = (mode == M_GEN_RET) ? s->thunkPc : s->resumePc;
    for (uint32_t i = floor; i < floor + s->nframes; i++) {
        /* a finally wrapper between the park and the boundary: its
         * OP_RETURN carries the pending return-completion through to
         * the generator's boundary (else the completion leaks into the
         * wrapper-call site's OP_POP and evaporates). Every frame above
         * the generator's own yield boundary — JS→JS wrapper frames
         * included — unwinds with the completion */
        vm->frames[i].retThrough =
            (mode == M_GEN_RET && vm->frames[i].retPc != YIELD_BOUNDARY)
                ? 1
                : 0;
    }
    int swallow = s->swallow; /* read before suspend_free */
    suspend_free(s);
    MValue out;
    if (mode == M_GEN_THROW) {
        /* throw v at the yield's landing: the parked frames' handlers
         * claim it (the body's try/catch, the fwdthrow law); nothing
         * catches -> it escapes the native to the .throw() caller
         * (node's law). If the body catches and later hands
         * control back, this exec C-returns the completion value */
        if (swallow) {
            /* the IteratorClose tier: a rejected return-promise on a
             * throw completion must not replace the pending completion
             * — the await had already happened (with rejection folded
             * to the sentinel), so land the sentinel at the await site
             * instead of throwing into the parked frames' handlers */
            push(vm, M_ITER_DONE);
            out = exec_impl_at(vm, floor, rpc, 0, M_UNDEFINED);
        } else {
            out = exec_impl_at(vm, floor, rpc, 1, v);
        }
    } else {
        push(vm, v); /* next: the injected value at the resume point;
                        ret: the pending return value for the thunk  */
        out = exec_impl_at(vm, floor, rpc, 0, M_UNDEFINED);
    }
    return out;
}

/* — the async drive —
 * Every next/return/throw on an async face mints a promise and queues
 * a [promise, kind, arg] triple (FIFO). The head settles:
 * - at the body's yields: {value, done:false}, adopting a yielded
 * promise per the await-value law (a rejected yield rejects the
 * request);
 * - at the body's return (or a return-thunk): {value, done:true};
 * - by an uncaught throw: the request rejects — the m_throw async
 * conversion, keyed on the body frame's asyncPromise = curReq,
 * does it without a single new unwind path;
 * a queued tail request immediately re-drives the same exec (one body
 * step per request, node's FIFO), an empty queue parks the frames,
 * and an OP_AWAIT mid-body parks on the awaited promise's reaction —
 * the continuation resumes inside the reaction runner and the next
 * yield/return arm (self-contained) settles whoever waits then. */

static void ag_req_push(MGenerator* g, MValue promise, int kind, MValue v) {
    if (g->reqs == M_UNDEFINED) {
        MArray* a = m_array_new();
        g->reqs = m_arr_value(a);
    }
    MArray* a = m_as_arr(g->reqs);
    m_array_set(a, a->len, promise);
    m_array_set(a, a->len, m_number_value((double)kind));
    m_array_set(a, a->len, v);
}

/* the head triple, or null when the queue ran dry */
static int ag_req_pop(MGenerator* g, MPromise** outP, int* outKind,
                      MValue* outV) {
    if (g->reqs == M_UNDEFINED) return 0;
    MArray* a = m_as_arr(g->reqs);
    if (a->len < 3) return 0;
    *outP = m_as_promise(a->items[0]);
    *outKind = (int)m_as_double(a->items[1]);
    *outV = a->items[2];
    for (uint32_t i = 3; i < a->len; i++)
        a->items[i - 3] = a->items[i];
    a->len -= 3;
    return 1;
}

/* settle a request per the DONE-state laws: next ->
 * undefined:true (the arg is chaff), return -> the arg:true, throw ->
 * reject (the async flavor's rethrow rides the promise) */
static void ag_settle_done_law(VM* vm, MPromise* p, int kind, MValue v) {
    if (kind == M_GEN_THROW) {
        /* the async throw-rethrow rides one rejection wrap too (the
         * caller's .catch runs a drain later) */
        MPromise* wrap = m_promise_new();
        m_promise_settle(vm, wrap, 2, v);
        m_promise_adopt(vm, p, wrap);
        return;
    }
    /* the suspendedStart/completed return lane (spec AsyncGenerator
     * .prototype.return step 8 + AsyncGeneratorAwaitReturn): the value
     * rides PromiseResolve(%Promise%, v) — the Get(v, "constructor")
     * leg is observable (a poisoned getter completes the awaiting-
     * return step with the abrupt completion, rejecting the request
     * with it — node-probed). An abrupt
     * travels to the reject rail synchronously in this drain (the
     * queue keeps FIFO order behind it); a normal completion suspends
     * the request on the resolution promise — the internal box rides
     * its reaction and settles {value: unwrapped, done: true} (or the
     * reason, on the reject rail) */
    if (kind == M_GEN_RET) {
        int isAbrupt = 0;
        MValue resolution = m_promise_resolve_value_capture(vm, v, &isAbrupt);
        if (isAbrupt) {
            m_promise_settle(vm, p, 2, resolution);
            return;
        }
        ag_resolve_req(vm, p, resolution, 1);
        return;
    }
    ag_resolve_req(vm, p, M_UNDEFINED, 1);
}

/* a completed body drains its queue: every waiting request takes the
 * done-state laws, FIFO */
void ag_drain_done(VM* vm, MGenerator* g) {
    MPromise* p;
    int kind;
    MValue v;
    while (ag_req_pop(g, &p, &kind, &v))
        ag_settle_done_law(vm, p, kind, v);
}

/* settle a fulfilled request with {value, done}: every resolution
 * rides the wrap chain (node: a plain 1-yield must not resolve in
 * the same drain a queued .then can observe) — a
 * promise value is adopted directly (spec AsyncGeneratorResolve's
 * await: a rejected promise rejects the request); anything else
 * boxes and settles through one fulfilled wrap so consumers run a
 * microtask later, node's AsyncGeneratorResolve queue law */
void ag_resolve_req(VM* vm, MPromise* p, MValue value, int done) {
    if (m_is_promise(value)) {
        /* spec AsyncGeneratorResolve: the promise is awaited, and the
         * unwrapped value is boxed {value, done}. Ride the intrinsic
         * then machinery with a single internal arm (a boxed this
         * carries p/done and which rail it belongs to); a rejection
         * travels the onR rail with the original reason — the target
         * promise then rejects with it, exactly the spec's await */
        m_promise_mark_handled(vm, m_as_promise(value));
        MObject* fbox = m_object_new();
        m_object_set(fbox, m_ptr_value(m_string_new("p", 1)),
                     m_promise_value(p));
        m_object_set(fbox, m_ptr_value(m_string_new("done", 4)),
                     m_number_value(done ? 1.0 : 0.0));
        m_object_set(fbox, m_ptr_value(m_string_new("reject", 6)), M_FALSE);
        MObject* rbox = m_object_new();
        m_object_set(rbox, m_ptr_value(m_string_new("p", 1)),
                     m_promise_value(p));
        m_object_set(rbox, m_ptr_value(m_string_new("reject", 6)), M_TRUE);
        MValue arm = m_fn_value(m_native_fn_at(vm,
            m_registry_offset(MREG_PROMISE_INTERNAL, 11)));
        MValue onF = m_promise_bind_this(vm, arm, m_obj_value(fbox));
        MValue onR = m_promise_bind_this(vm, arm, m_obj_value(rbox));
        (void)m_promise_then_internal(vm, value, onF, onR);
        return;
    }
    /* spec AsyncGeneratorCompleteStep: the capability's Resolve is
     * called directly at the completion point — the request promise
     * settles synchronously with the fresh {value, done} result; its
     * reactions enqueue now. */
    m_promise_settle(vm, p, 1, m_gen_result(value, done));
}

/* the async drive loop: owns the node while requests pend. Returns
 * the first request's promise (the caller of ag() sees it now). */
static MValue gen_adrive(VM* vm, MGenerator* g, MPromise* first,
                         int firstKind, MValue firstV) {
    MValue firstReq = m_promise_value(first);
    ag_req_push(g, firstReq, firstKind, firstV);
    if (g->driving)
        return firstReq; /* an in-flight drive consumes the queue  */
    g->driving = 1;
    for (;;) {
        MPromise* p = NULL;
        int kind = 0;
        MValue v = M_UNDEFINED;
        if (!ag_req_pop(g, &p, &kind, &v)) {
            g->driving = 0;
            return firstReq; /* parked-or-idle: the queue drain ends  */
        }
        if (!g->isAsync) { /* never: the route is the async natives only */
            g->driving = 0;
            ag_settle_done_law(vm, p, kind, v);
            return firstReq;
        }
        if (g->done) {
            ag_settle_done_law(vm, p, kind, v);
            continue; /* FIFO done-laws drain in order               */
        }
        g->curReq = m_promise_value(p);
        uint32_t sp0 = vm->sp;
        MValue out;
        if (g->state == M_GEN_FRESH) {
            /* the never-ran laws: return/throw settle the head
             * request without a body step (params bound at the g() call
             * already) — the same done-state laws a drained generator
             * would apply; next() drives the call-time ghost's capture */
            if (kind == M_GEN_RET || kind == M_GEN_THROW) {
                g->done = 1;
                g->state = M_GEN_DONE;
                g->curReq = M_UNDEFINED;
                ag_settle_done_law(vm, p, kind, v);
                continue; /* the queue drains with the done laws */
            }
            MSuspend* s = g->sus;
            g->sus = NULL;
            out = gen_resume(vm, g, s, M_GEN_NEXT, v, sp0);
        } else if (g->sus) {
            /* the parked body: the resume must carry the new head as
             * its request context (the captured floor's asyncPromise
             * would still name the request that already settled) */
            MSuspend* s = g->sus;
            g->sus = NULL;
            out = gen_resume(vm, g, s, kind, v, sp0);
            /* the resumed floor carries the new head request as its
             * asyncPromise — see gen_resume's splice below */
        } else {
            /* a delegate drive parked mid-protocol: re-run it through
             * the same loop entry (the delegate's state, not frames,
             * holds the position — the drive marches the delegate
             * step-by-step through the request queue) */
            (void)out;
            out = M_UNDEFINED;
            g->driving = 0;
            m_fatal("corrupt async drive: no frames, no delegate state");
        }
        vm->sp = sp0;
        /* the drive outcome (settling + park/continue happened inside
         * the arms — they are self-contained) */
        if (g->state == M_GEN_AWAITING)
            return firstReq; /* the reaction continues the drive     */
        if (g->driving == 0)
            return firstReq; /* the arms parked with an empty queue    */
        /* else: the arms queued more work — loop */
    }
}

/* the exported async entry: mint + enqueue + kick (the natives call
 * this; the sync natives keep m_gen_drive) */
MValue m_gen_adrive(struct VM* vm, struct MGenerator* g, int kind, MValue v) {
    MPromise* p = m_promise_new();
    return gen_adrive(vm, g, p, kind, v);
}

static MValue gen_drive_impl(struct VM* vm, struct MGenerator* g, int kind,
                             MValue v, uint32_t sp0) {
    if (g->state == M_GEN_FRESH) {
        /* the never-ran laws: return() answers without a body step
         * (throw() is intercepted in the wrapper before driving). A
         * next() drives the call-time ghost's capture — the parameter
         * prologue already ran at the g() call, so resume at
         * the prologue-end marker; the opcode drops the injected value
         * and the body runs */
        if (kind == M_GEN_RET) {
            g->done = 1;
            g->state = M_GEN_DONE;
            return m_gen_result(v, 1);
        }
        MSuspend* s = g->sus;
        g->sus = NULL;
        MValue out = gen_resume(vm, g, s, M_GEN_NEXT, M_UNDEFINED, sp0);
        return gen_completion(vm, g, out, sp0);
    }
    if (g->state == M_GEN_DELEG) {
        /* — the yield* drives: every completion is forwarded into the
         * delegate first (the fwd/fwdthrow laws); the body only sees
         * the delegate's terminal results —
         * next: delegate.next(v): done -> resume the body with the
         * result value at resumePc (the yield* expression's
         * value); not-done -> the result is the answer
         * return: no return method -> the body takes the return
         * completion (thunk) of v; with one -> delegate's
         * done -> body takes the return completion of the
         * delegate's value (the "fwd" probe); not-done -> the
         * result pipes out and the pending return evaporates
         * (the ret-fin law, generalized through the delegate)
         * throw: no throw method -> close + TypeError out; with one
         * -> delegate.throw(v): done -> body resumes with the
         * value; not-done -> pipes out */
        /* detach the parked capture for the protocol march: no body
         * frames are live at this level, so every abrupt is delivered
         * into the body (gen_resume in throw mode re-arms its handlers
         * at the resume point); nothing longjmps to the caller. The
         * local copy of the capture feeds gen_resume at retirement or
         * re-attaches on the intermediate-yield exit */
        MSuspend* s = g->sus;
        g->sus = NULL;
        MValue itv = g->delegate;
        const char* mname = kind == M_GEN_NEXT ? "next" :
                            kind == M_GEN_RET ? "return" : "throw";
        int aerr = 0;
        MValue mth;
        if (kind == M_GEN_NEXT) {
            /* cached at the first pull — node's one-read law */
            mth = g->delegateNext;
        } else {
            /* return/throw are GetMethod'd per forwarded drive (node's
             * law, probed: three returns, three reads of the getter) */
            mth = m_get_absorbing(vm, itv,
                m_ptr_value(m_string_new(mname,
                                         (uint32_t)strlen(mname))),
                &aerr);
            if (aerr) {
                MValue out = gen_resume(vm, g, s, M_GEN_THROW, mth, sp0);
                return gen_completion(vm, g, out, sp0);
            }
        }
        if (kind == M_GEN_THROW && !m_is_fn(mth)) {
            /* protocol violation — IteratorClose(iterator, normal):
             * a return() runs if present, argument undefined; the
             * getter throw / the call throw / a non-object result all
             * propagate into the body (the rtrn-get-err, rtrn-call-err
             * and rtrn-call-non-obj rows); then a TypeError enters the
             * body */
            MValue retFn = m_get_absorbing(
                vm, itv, m_ptr_value(m_string_new("return", 6)), &aerr);
            if (aerr) {
                MValue out = gen_resume(vm, g, s, M_GEN_THROW, retFn, sp0);
                return gen_completion(vm, g, out, sp0);
            }
            if (m_is_fn(retFn)) {
                int t2 = 0;
                MValue r2 = m_call_absorbing_this0(vm, retFn, itv, &t2);
                if (t2) {
                    MValue out = gen_resume(vm, g, s, M_GEN_THROW, r2, sp0);
                    return gen_completion(vm, g, out, sp0);
                }
                if (!value_is_object_like(r2)) {
                    MValue terr = m_error_value(vm, "TypeError",
                            "Iterator result is not an object");
                    MValue out = gen_resume(vm, g, s, M_GEN_THROW, terr, sp0);
                    return gen_completion(vm, g, out, sp0);
                }
            }
            {
                MValue terr = m_error_value(vm, "TypeError",
                    "The iterator does not have a 'throw' method "
                    "(Mikro profile text)");
                MValue out = gen_resume(vm, g, s, M_GEN_THROW, terr, sp0);
                return gen_completion(vm, g, out, sp0);
            }
        }
        if (kind == M_GEN_RET && !m_is_fn(mth)) {
            if (mth == M_UNDEFINED) {
                /* no return method: the body unwinds with the pending
                 * return completion (the thunk) — {done:true, v} */
                MValue out = gen_resume(vm, g, s, M_GEN_RET, v, sp0);
                return gen_completion(vm, g, out, sp0);
            }
            /* present-but-non-callable: GetMethod's TypeError */
            {
                MValue terr = m_error_value(vm, "TypeError",
                    "The iterator does not have a 'return' method "
                    "(Mikro profile text)");
                MValue out = gen_resume(vm, g, s, M_GEN_THROW, terr, sp0);
                return gen_completion(vm, g, out, sp0);
            }
        }
        if (!m_is_fn(mth)) {
            /* next (cache lost — unreachable) or throw non-callable:
             * GetMethod's TypeError into the body */
            char nb[160];
            snprintf(nb, sizeof nb,
                     "The iterator does not have a '%s' method "
                     "(Mikro profile text)", mname);
            MValue terr = m_error_value(vm, "TypeError", nb);
            MValue out = gen_resume(vm, g, s, M_GEN_THROW, terr, sp0);
            return gen_completion(vm, g, out, sp0);
        }
        int threw = 0;
        MValue bound = m_fn_bind(vm, mth, &itv, 1);
        MValue res = m_call_absorbing(vm, bound, v, &threw);
        if (threw) { /* the delegate's error enters the body           */
            MValue out = gen_resume(vm, g, s, M_GEN_THROW, res, sp0);
            return gen_completion(vm, g, out, sp0);
        }
        if (!value_is_object_like(res)) {
            char eb[192];
            snprintf(eb, sizeof eb, "Iterator result %s is not an object",
                     m_str_utf8dup(m_inspect(vm, res)));
            MValue terr = m_error_value(vm, "TypeError", eb);
            MValue out = gen_resume(vm, g, s, M_GEN_THROW, terr, sp0);
            return gen_completion(vm, g, out, sp0);
        }
        aerr = 0;
        MValue doneV = m_get_absorbing(vm, res,
            m_ptr_value(m_string_new("done", 4)), &aerr);
        if (aerr) { /* the done getter throws — into the body          */
            MValue out = gen_resume(vm, g, s, M_GEN_THROW, doneV, sp0);
            return gen_completion(vm, g, out, sp0);
        }
        if (!m_truthy(doneV)) {
            /* intermediate yield: the delegate's own result object is
             * the answer (node's identity law); .value is never read */
            g->sus = s;
            return res;
        }
        /* retirement: IteratorValue — read once, always */
        aerr = 0;
        MValue rv = m_get_absorbing(vm, res,
            m_ptr_value(m_string_new("value", 5)), &aerr);
        if (aerr) { /* the value getter throws — into the body         */
            MValue out = gen_resume(vm, g, s, M_GEN_THROW, rv, sp0);
            return gen_completion(vm, g, out, sp0);
        }
        /* next/throw retirement attains the value (the body resumes
         * with it); return retirement completes the pending return
         * through the thunk. The retirement bookkeeping happens before
         * the body runs — gen_resume executes it, and it may start a
         * new delegation whose state this block would clobber on the
         * way out */
        g->delegate = M_UNDEFINED;
        g->delegateNext = M_UNDEFINED;
        g->state = M_GEN_YIELD;
        {
            int mode = (kind == M_GEN_RET) ? M_GEN_RET : M_GEN_NEXT;
            MValue out = gen_resume(vm, g, s, mode, rv, sp0);
            return gen_completion(vm, g, out, sp0);
        }
    }
    /* parked at a plain OP_YIELD */
    MSuspend* s = g->sus;
    g->sus = NULL;
    MValue out = gen_resume(vm, g, s, kind, v, sp0);
    return gen_completion(vm, g, out, sp0);
}

MValue m_gen_drive(struct VM* vm, struct MGenerator* g, int kind, MValue v) {
    uint32_t sp0 = vm->sp;
    /* the executing-state law first: an in-flight drive means this call
     * is re-entrant — TypeError (spec "Generator is already running") */
    if (g->driving)
        m_throw_named(vm, "TypeError", "Generator is already running");
    if (!g->sus && !g->done) {
        /* the abrupt-completion law: if an external throw escapes the body,
         * gen_completion never runs and the node is left in the
         * no-suspend limbo — spec says the generator is complete, so
         * collapse into the done-state laws instead of dereferencing
         * a null suspend below (every drive arm requires sus) */
        g->done = 1;
        g->state = M_GEN_DONE;
        g->driving = 0;
    }
    if (g->done) {
        /* the done-state laws: next -> undefined:true (the
         * injected value is chaff — post-done), return -> arg:true,
         * throw -> rethrow at the .throw() caller */
        if (kind == M_GEN_THROW) m_throw(vm, v);
        if (kind == M_GEN_RET) return m_gen_result(v, 1);
        return m_gen_result(M_UNDEFINED, 1);
    }
    /* the never-ran throw law (spec: throw() before the first next()
     * rethrows at the caller without stepping the body — and the
     * generator is completed, not left fresh) */
    if (g->state == M_GEN_FRESH && kind == M_GEN_THROW) {
        g->done = 1;
        g->state = M_GEN_DONE;
        m_throw(vm, v);
    }
    g->driving = 1;
    MValue out = gen_drive_impl(vm, g, kind, v, sp0);
    g->driving = 0;
    return out;
}
