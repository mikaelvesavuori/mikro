/*
 * Timers — wall-clock. setTimeout fires once, setInterval repeats.
 * The event loop (loop.c) polls until no live (non-unref'd) timer and no
 * registered fd remains; timers fire in (due, seq) order; callbacks that
 * throw propagate as uncaught exceptions (loud, like Node's default).
 * `unref()` detaches the timer from loop liveness (it never fires once
 * nothing else is pending). 0ms-rearming timers starve the loop exactly
 * like Node — there is no artificial drain bound anymore; the slice
 * bound is TIMER_MAX.
 */
#include "timer.h"
#include "host.h"
#include "object.h"
#include "gc.h"
#include "value.h"
#include "vm.h"

#include <math.h>
#include <string.h>
#include <time.h>

#define TIMER_MAX 1024       /* armed at once; m_fatal beyond (slice bound) */

typedef struct {
    uint32_t id;
    MValue callback;
    double delay;
    uint32_t seq;
    int64_t dueMs;              /* monotonic deadline */
    uint8_t live;
    uint8_t isInterval;
    uint8_t unref;
    /* the callback arguments every timer family member
     * forwards (setTimeout(fn, ms, ...args) and setImmediate(fn,
     * ...args) — node-pinned: immediates take them from position 1) */
    MValue xargs[6];
    uint32_t nxargs;
} MTimer;

static int64_t m_timer_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000L);
    return (int64_t)time(NULL) * 1000; /* wall-clock fallback */
}

static MTimer sTimers[TIMER_MAX];
static uint32_t sSeq;
static uint32_t sId;

static MObject* sTimerProto = NULL;

static MValue hidden_key(const char* s) {
    return m_ptr_value(m_string_new(s, (uint32_t)strlen(s)));
}

static uint32_t timer_id_of(MValue v);

static MValue native_timer_unref(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "Timer.prototype.unref called on a non-timer receiver");
    uint32_t id = timer_id_of(thisv);
    if (id == 0) return thisv;
    for (uint32_t i = 0; i < TIMER_MAX; i++)
        if (sTimers[i].live && sTimers[i].id == id) {
            sTimers[i].unref = 1;
            break;
        }
    return thisv;
}

static const MNativeEntry kTimerNatives[] = {
    {"unref", native_timer_unref},
};

const MNativeEntry* m_timer_natives(uint32_t* count) {
    *count = sizeof kTimerNatives / sizeof kTimerNatives[0];
    return kTimerNatives;
}

static MTimer* timer_alloc(void) {
    for (uint32_t i = 0; i < TIMER_MAX; i++)
        if (!sTimers[i].live) return &sTimers[i];
    return NULL;
}

/* register a native one-shot receiving one MValue — AbortSignal.timeout
 * rides it (the callback is any registry native; the argument is rooted
 * like any timer argument) */
void m_timer_register_native_once(VM* vm, double delayMs, MFn* cb, MValue arg) {
    (void)vm;
    MTimer* t = timer_alloc();
    if (!t) m_fatal("timer queue full");
    t->id = ++sId;
    t->callback = m_fn_value(cb);
    t->delay = delayMs;
    t->seq = ++sSeq;
    t->dueMs = m_timer_now_ms() + (int64_t)delayMs;
    t->live = 1;
    t->isInterval = 0;
    t->unref = 0;
    t->nxargs = 1;
    t->xargs[0] = arg;
}


static uint32_t timer_id_of(MValue v) {
    if (!m_is_obj(v)) return 0;
    MValue d = m_object_get(m_as_obj(v), hidden_key("\x01" "timerId"));
    return m_is_number(d) ? (uint32_t)m_as_double(d) : 0;
}

static MValue set_timer_common(VM* vm, MValue thisv, MValue* args, uint32_t argc,
                               int isInterval) {
    (void)thisv;
    if (argc < 1 || !m_is_fn(args[0]))
        m_throw_named(vm, "TypeError", "the timer callback must be a function");
    double delay = 0.0;
    uint32_t argStart = (uint32_t)(isInterval == 2 ? 1 : 2); /* immediate: no delay */
    if (argc >= 2 && isInterval != 2) {
        delay = m_to_number_value(vm, args[1]);
        if (isnan(delay) || delay < 0.0) delay = 0.0;
    }
    MTimer* t = timer_alloc();
    if (!t) m_fatal("timer queue full");
    t->id = ++sId;
    t->callback = args[0];
    t->delay = delay;
    t->seq = ++sSeq;
    t->dueMs = m_timer_now_ms() + (int64_t)delay;
    t->live = 1;
    t->isInterval = (uint8_t)(isInterval == 1);
    t->unref = 0;
    /* forward the extra arguments */
    t->nxargs = 0;
    for (uint32_t i = argStart; i < argc && t->nxargs < 6; i++)
        t->xargs[t->nxargs++] = args[i];

    if (!sTimerProto) {
        sTimerProto = m_object_new();
        uint32_t base = m_registry_offset(MREG_TIMER, 0);
        MFn* fn = m_native_fn_at(vm, base);
        m_native_fn_set_name(fn, "unref");
        m_object_set(sTimerProto, hidden_key("unref"), m_fn_value(fn));
    }
    MObject* o = m_object_new();
    o->proto = sTimerProto;
    m_object_set(o, hidden_key("\x01" "timerId"), m_number_value((double)t->id));
    return m_obj_value(o);
}

static MValue native_set_timeout(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    return set_timer_common(vm, thisv, args, argc, 0);
}
static MValue native_set_interval(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    return set_timer_common(vm, thisv, args, argc, 1);
}

static MValue native_clear_timeout(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc == 0) return M_UNDEFINED;
    uint32_t id = timer_id_of(args[0]);
    if (id == 0) return M_UNDEFINED; /* not a timer: silently ignored, like Node */
    for (uint32_t i = 0; i < TIMER_MAX; i++)
        if (sTimers[i].live && sTimers[i].id == id) {
            sTimers[i].live = 0;
            break;
        }
    return M_UNDEFINED;
}

static const MNativeEntry kSetTimeoutImpl[] = {
    {"setTimeout", native_set_timeout},
};
static const MNativeEntry kSetIntervalImpl[] = {
    {"setInterval", native_set_interval},
};
static const MNativeEntry kClearTimeoutImpl[] = {
    {"clearTimeout", native_clear_timeout},
};
static const MNativeEntry kClearIntervalImpl[] = {
    {"clearInterval", native_clear_timeout},
};
/* setImmediate(cb) ≈ a 0-delay one-shot timer, drained on the next loop
 * iteration; the slice passes no arguments to the callback (deviation) */
static MValue native_set_immediate(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (argc < 1 || !m_is_fn(args[0]))
        m_throw_named(vm, "TypeError", "the immediate callback must be a function");
    return set_timer_common(vm, thisv, args, argc, 2);
}
static MValue native_clear_immediate(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    return native_clear_timeout(vm, thisv, args, argc);
}
static const MNativeEntry kSetImmediateImpl[] = {
    {"setImmediate", native_set_immediate},
};
static const MNativeEntry kClearImmediateImpl[] = {
    {"clearImmediate", native_clear_immediate},
};

const MNativeEntry* m_set_timeout_natives(uint32_t* count) {
    *count = sizeof kSetTimeoutImpl / sizeof kSetTimeoutImpl[0];
    return kSetTimeoutImpl;
}
const MNativeEntry* m_clear_timeout_natives(uint32_t* count) {
    *count = sizeof kClearTimeoutImpl / sizeof kClearTimeoutImpl[0];
    return kClearTimeoutImpl;
}
const MNativeEntry* m_set_interval_natives(uint32_t* count) {
    *count = sizeof kSetIntervalImpl / sizeof kSetIntervalImpl[0];
    return kSetIntervalImpl;
}
const MNativeEntry* m_clear_interval_natives(uint32_t* count) {
    *count = sizeof kClearIntervalImpl / sizeof kClearIntervalImpl[0];
    return kClearIntervalImpl;
}
const MNativeEntry* m_set_immediate_natives(uint32_t* count) {
    *count = sizeof kSetImmediateImpl / sizeof kSetImmediateImpl[0];
    return kSetImmediateImpl;
}
const MNativeEntry* m_clear_immediate_natives(uint32_t* count) {
    *count = sizeof kClearImmediateImpl / sizeof kClearImmediateImpl[0];
    return kClearImmediateImpl;
}

/* Wall-clock firing, driven by the loop */
int m_timer_live_count(void) {
    int n = 0;
    for (uint32_t i = 0; i < TIMER_MAX; i++)
        if (sTimers[i].live && !sTimers[i].unref) n++;
    return n;
}

int m_timer_next_due_ms(void) {
    int64_t now = m_timer_now_ms();
    int64_t best = INT64_MAX;
    for (uint32_t i = 0; i < TIMER_MAX; i++) {
        if (!sTimers[i].live || sTimers[i].unref) continue;
        if (sTimers[i].dueMs < best) best = sTimers[i].dueMs;
    }
    if (best == INT64_MAX) return 0;
    int64_t ms = best - now;
    return ms > 0 ? (int)ms : 0;
}

void m_timer_fire_due(VM* vm) {
    for (;;) {
        int64_t now = m_timer_now_ms();
        int best = -1;
        for (uint32_t i = 0; i < TIMER_MAX; i++) {
            if (!sTimers[i].live || sTimers[i].dueMs > now) continue;
            if (best < 0) { best = (int)i; continue; }
            if (sTimers[i].dueMs < sTimers[best].dueMs ||
                (sTimers[i].dueMs == sTimers[best].dueMs &&
                 sTimers[i].seq < sTimers[best].seq))
                best = (int)i;
        }
        if (best < 0) return;
        MTimer* t = &sTimers[best];
        if (t->isInterval) t->dueMs = now + (int64_t)t->delay;
        else t->live = 0;
        int threw = 0;
        MValue ret;
        if (t->nxargs) {
            ret = m_call_absorbing_va(vm, t->callback, t->xargs, t->nxargs,
                                      &threw);
        } else {
            ret = m_call_absorbing(vm, t->callback, M_UNDEFINED, &threw);
        }
        /* microtask boundary: the callback's settles queued reactions;
         * they run now, in creation order, before the next timer (an
         * uncaught callback exception kills the process before any
         * microtask — node does the same) */
        if (!threw) m_jobs_drain(vm);
        if (threw)
            m_throw(vm, ret); /* uncaught in the callback: out as an exception */
        /* GC safe point, per callback: the callback's C frame has fully
         * returned (m_call_absorbing completed) and `t` points into the
         * static timer table, never the heap. A 1ms-rearmed interval
         * fires whole runs inside this loop — the loop.c post-batch
         * point would see none of it. */
        gc_safe_point();
    }
}

/* — GC integration: armed timers hold their callbacks — */
static void roots_timer(void) {
    for (int i = 0; i < TIMER_MAX; i++) {
        if (sTimers[i].live) gc_mark_v(sTimers[i].callback);
        for (uint32_t a = 0; a < sTimers[i].nxargs; a++)
            if (sTimers[i].live) gc_mark_v(sTimers[i].xargs[a]);
    }
    /* the lazily-minted Timeout/Interval prototype — GC slab singleton */
    if (sTimerProto) gc_mark_any(sTimerProto);
}

void timer_gc_boot(void) { gc_add_roots(roots_timer); }

void timer_gc_mark(void) {
    for (int i = 0; i < TIMER_MAX; i++) {
        if (sTimers[i].live) gc_mark_v(sTimers[i].callback);
        for (uint32_t a = 0; a < sTimers[i].nxargs; a++)
            if (sTimers[i].live) gc_mark_v(sTimers[i].xargs[a]);
    }
}
