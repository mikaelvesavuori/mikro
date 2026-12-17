#ifndef MIKRO_GC_H
#define MIKRO_GC_H

/*
 * Mark-sweep garbage collector. Exact roots, stop-the-world, collected
 * only at safe points: the outermost interpreter boundary (dispatch top)
 * and loop quiescence — never inside a native frame, whose C locals
 * hold raw payload pointers the collector must not invalidate.
 *
 * Every managed struct begins with a GcNode header; a tagged MValue's
 * payload points at the struct, so the payload doubles as the node
 * pointer (gc_mark_any casts and reads the head). Natives (static MFn
 * entries, never registry-registered) carry MFN_NATIVE and are skipped
 * by the fn tracer — their FnProp side objects are rooted explicitly.
 *
 * Managed types: MString, MObject, MArray, MSet, MMap, MBuffer,
 * MSymbol, MFn (closures/bound trampolines), MUpvalue cells, MPromise,
 * MReaction, MDate, MHash, MCipher.
 *
 * Knobs: MIKRO_GC=0 disables collection (everything leaks); MIKRO_GC_TRACE=1 prints
 * one stats line per collection. The allocation budget (bytes since the
 * last collection) arms a pending flag; the safe-point check collects.
 */

#include "common.h"

typedef enum {
    GC_OBJ,
    GC_ARR,
    GC_SET,
    GC_MAP,
    GC_BUFFER,
    GC_STRING,
    GC_SYMBOL,
    GC_FN,
    GC_UPVALUE,
    GC_PROMISE,
    GC_REACTION,
    GC_DATE,
    GC_HASH,
    GC_CIPHER,
    GC_THISCELL, /* the derived-ctor this-binding home (vm.c-owned) */
    GC_GEN,      /* a generator instance : node + suspended
                   * frames + delegate state; the JS face is a plain
                   * object holding this node in a hidden slot */
    GC_WREF,     /*  a WeakRef record or a FinalizationRegistry
                   * registration — the first weak-edge nodes. The
                   * tracer never marks target/token (the whole tier);
                   * the sweep-side observation runs post-mark */
    GC_ARRAYBUFFER, /* the shared byte buffer (ArrayBuffer/views)        */
    GC_TYPEDARRAY,  /* a typed-array view (no element storage)           */
    GC_DATAVIEW,    /* a DataView                                        */
    GC_FREG,     /*  the FinalizationRegistry record (callback +
                   * its registrations; the cells' held values are
                   * strong through the registration nodes) */
    GC_COUNT
} GcType;

typedef struct GcNode {
    struct GcNode* next; /* the all-objects list */
    uint8_t type;        /* GcType */
    uint8_t mark;       /* mark bit; cleared in sweep */
    uint32_t size;      /* the byte cost charged at gc_alloc (drives
                         * the heapUsed/heapTotal accounting) */
} GcNode;

/* allocation: links the node, zeroes the mark, accounts the bytes.
 * Returns a pointer usable as the struct (the node is its head). */
void* gc_alloc(GcType t, size_t size);

/* one full mark-sweep cycle; sweeps every unmarked node through the
 * registered finalizers. Only safe at the defined safe points. */
void gc_collect(void);

/* the safe-point gate: collects when armed and the caller is the
 * outermost interpreter run (depth check lives in vm.c, which calls
 * this only when its own depth counter is 1). */
void gc_safe_point(void);

/* runtime toggles (env) — callers gate collection through these */
int gc_enabled(void);

/* roots + tracing: each subsystem registers an enumerator that marks its
 * reachable values via gc_mark_v / gc_mark_any; tracers walk one
 * managed struct's children. `self` is the struct pointer (node head
 * included). */
size_t gc_heap_allocated(void);
size_t gc_heap_used(void);
void gc_add_roots(void (*fn)(void));
void gc_set_tracer(GcType t, void (*trace)(void* self));
void gc_set_finalizer(GcType t, void (*fini)(void* self));
void gc_set_post_mark(void (*fn)(void)); /*   weak-edge observation */

/* marking API: value-tagged or raw-payload (any node pointer).
 * gc_mark_node pushes a known node without the fn dispatch — the
 * fn-payload fast path (vm.c) uses it to avoid mutual recursion. */
void gc_mark_v(uint64_t v); /* MValue */
void gc_mark_any(void* payload);
void gc_mark_node(void* payload);

/* boot: tracers/finalizers/root enumerators are static per module; each
 * module exposes a single *_gc_boot hook called once from here. */
void gc_boot(void);

#endif
