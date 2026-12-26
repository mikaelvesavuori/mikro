/*
 * Mark-sweep GC — implementation. See gc.h for the tier contract.
 *
 * The tracer/finalizer split: gc.c owns the registry, the mark worklist
 * and the sweep, but each managed type's children are walked by the
 * module that owns the struct (object.c containers, vm.c closures and
 * upvalue cells, modules.c crypto contexts). The value-space types with
 * dedicated tags all live in object.h/value.h and are traced here.
 * MFn is vm.c-private: its tag routes through m_gc_mark_fn_payload,
 * which skips natives (static, unregistered) and marks closures whose
 * GcNode header the payload doubles as.
 */
#include "gc.h"
#include "value.h"
#include "object.h"
#include "vm.h"

#include <stdint.h>
#include <sys/mman.h>

/* MAP_ANONYMOUS/MAP_ANON visibility differs across libc/strict-POSIX
 * combos; fall back to the raw values per-platform (Darwin 0x1000,
 * Linux/musl 0x20) */
#if defined(MAP_ANONYMOUS)
#define MIKRO_MAP_PRIVATE_ANON (MAP_PRIVATE | MAP_ANONYMOUS)
#elif defined(MAP_ANON)
#define MIKRO_MAP_PRIVATE_ANON (MAP_PRIVATE | MAP_ANON)
#elif defined(__APPLE__)
#define MIKRO_MAP_PRIVATE_ANON (MAP_PRIVATE | 0x1000)
#else
#define MIKRO_MAP_PRIVATE_ANON (MAP_PRIVATE | 0x20)
#endif

/* vm.c: the fn tag needs the private struct (native-vs-closure split) */
extern void m_gc_mark_fn_payload(void* payload);
/* module *_gc_boot hooks, called once from gc_boot below */
extern void vm_gc_boot(void);
extern void object_gc_boot(void);
extern void modules_gc_boot(void);
extern void timer_gc_boot(void);
extern void events_gc_boot(void);
extern void net_gc_boot(void);
extern void host_gc_boot(void);   /* spawnSelf outstanding-job roots */
extern void m_fetch_gc_boot(void); /*  the streaming body slots */
extern void m_eventsource_gc_boot(void); /*  the SSE slots */
extern void m_ws_gc_boot(void); /*  the WS connection slots */
extern void stdin_gc_boot(void); /*  the stdin object + readline consumer contexts */

typedef void (*GcTraceFn)(void* self);
typedef void (*GcFreeFn)(void* self);

static GcNode* sHead;
static size_t sNodeCount;
static size_t sSinceCollect;
static size_t sHeapBytes;   /* managed bytes currently allocated —
                                 heapTotal in process.memoryUsage() */
static size_t sHeapUsed;    /* managed bytes that survived the last
                                 collection (heapUsed). Updated only at
                                 sweep: between collections heapUsed holds
                                 the last known live set while heapTotal
                                 grows — the same cadence V8's heapUsed
                                 keeps (it only moves on scavenge) */
static int sSweptOnce;      /* heapUsed is exact only after a sweep runs;
                                 until then everything allocated is
                                 conservatively live */
static int sPending;
static int sInGc;
static int sEnabled = 1;
static int sTrace;
static size_t sThreshold = 8u << 20; /* bytes of growth per cycle */

static GcTraceFn sTracers[GC_COUNT];
static GcFreeFn sFinalizers[GC_COUNT];
static void (*sRoots[32])(void);
static int sRootCount;

/* the mark worklist: explicit stack, grown geometrically — mirror chains
 * (proto chains, containments) never recurse in C */
static GcNode** sMarkStack;
static size_t sMarkTop, sMarkCap;

static void gc_env_init(void) {
    static int done;
    if (done) return;
    done = 1;
    const char* off = getenv("MIKRO_GC");
    if (off && strcmp(off, "0") == 0) sEnabled = 0;
    const char* tr = getenv("MIKRO_GC_TRACE");
    if (tr && *tr && strcmp(tr, "0") != 0) sTrace = 1;
    /* probing knob: zero the growth threshold so every safe
     * point collects — the gc-dependent laws (deref-after-death,
     * finalization delivery order) become observable deterministically
     * without exposing a gc() global (out-of-profile by law; the t262
     * gc-flag tests stay SKIP_FLAG in the census) */
    const char* eager = getenv("MIKRO_GC_EAGER");
    if (eager && *eager && strcmp(eager, "0") != 0) sThreshold = 0;
}

void gc_add_roots(void (*fn)(void)) {
    if (sRootCount >= 32) m_fatal("too many GC root enumerators (profile bound)");
    sRoots[sRootCount++] = fn;
}

void gc_set_tracer(GcType t, void (*trace)(void* self)) { sTracers[t] = trace; }

void gc_set_finalizer(GcType t, void (*fini)(void* self)) { sFinalizers[t] = fini; }

/* the post-mark hook — called after the worklist drains (mark
 * bits are final) and before the sweep frees anything. The weak-edges
 * tier reads the bits: a WeakRef or registration whose target node is
 * unmarked dies here, in-place, while every node is still allocated. */
static void (*sPostMark)(void);
void gc_set_post_mark(void (*fn)(void)) { sPostMark = fn; }

int gc_enabled(void) { return sEnabled; }

/* the heap face for process.memoryUsage(): managed bytes currently
 * allocated. heapUsed and heapTotal are the same number in this GC —
 * every allocated managed byte is live or awaiting sweep; there is no
 * reserved-but-unused managed heap. With MIKRO_GC=0 this is the running
 * total too (sweep never runs). */
size_t gc_heap_allocated(void) { return sHeapBytes; }
size_t gc_heap_used(void) { return sSweptOnce ? sHeapUsed : sHeapBytes; }

/* — the small-node slab arena —
 *
 * The measured allocation shape is bump-then-sweep-once: nodes are
 * minted in tight loops (promises, reactions, bound faces, strings —
 * ~130 per op in the piko tiers) and the collector almost never runs
 * between them (safe points are sparse mid-loop), so virtually every
 * node pays a malloc tiny-zone round trip and the one sweep frees a
 * quarter-billion of them. The arena moves small payloads (≤1 KB)
 * onto aligned slabs: allocation is a cursor bump, the slab's memory
 * is owned once and recycled wholesale.
 *
 * The observable law is untouched, by construction: every node —
 * slab-born or malloc'd — still threads the one global sHead chain,
 * so mark, the weak-edge post-mark pass, finalizer delivery, the
 * byte ledgers (sHeapBytes/sHeapUsed/sSinceCollect), node counts and
 * process.memoryUsage() behave exactly as before; the sweep only
 * changes WHERE the dead bytes go — a malloc'd node frees itself, a
 * slab node just unlinks (its slab reclaims when its last live node
 * dies, at whole-slab granularity: partially-live slabs stay — the
 * eager-mode loops re-populate them quickly). Slabs are 64 KB and
 * aligned so a node's slab is a mask away; the discriminator is
 * n->size: everything ≤ SLAB_ALLOC_MAX is slab-born, the rest
 * malloc'd. */
#define SLAB_BITS 16
#define SLAB_SIZE (1u << SLAB_BITS)
#define SLAB_ALLOC_MAX 1024u
#define SLAB_HDR (64u) /* covers GcSlab + keeps the bump 16-aligned */

typedef struct GcSlab {
    struct GcSlab* allNext;   /* the every-slab chain */
    struct GcSlab* freeNext;  /* the recycled list */
    uint32_t used;
    uint32_t liveAfter;       /* live nodes at the last sweep pass */
    uint64_t magic;
} GcSlab;

static GcSlab* sSlabAll;
static GcSlab* sSlabCur;
static GcSlab* sSlabFreeList;
#define SLAB_MAGIC_UINT64 0x93a27b4d5e11c001ULL
/* cap on slabs retained on the free list for reuse; the rest are freed
 * back to the allocator at sweep time. Without a cap the arena grew
 * without bound under sustained request load — every slab ever created
 * stayed resident, ~64 KiB each, while the managed heap stayed tiny. */
#define SLAB_CACHE_MAX 8
static int sSlabFreeCount = 0;

static GcSlab* slab_new(void) {
    /* Slabs are acquired with one mmap of SLAB_SIZE*2 - 4096 and the
     * unaligned fringes are returned to the kernel at birth, leaving a
     * page-aligned, SLAB_SIZE-aligned 64 KiB slab. slab_of() masks a
     * node pointer to SLAB_SIZE, so 64 KiB alignment is mandatory; a
     * bare mmap would only guarantee page alignment. MAP_ANONYMOUS
     * guarantees zero-filled pages, so fresh slabs need no memset
     * (recycled slabs are zeroed at sweep time instead). */
    size_t over = SLAB_SIZE * 2 - 4096; /* an aligned slab always fits */
    uint8_t* p = mmap(NULL, over, PROT_READ | PROT_WRITE,
                      MIKRO_MAP_PRIVATE_ANON, -1, 0);
    if (p == MAP_FAILED) m_fatal("out of memory (slab)");
    uintptr_t a = (uintptr_t)p;
    uintptr_t aligned = (a + SLAB_SIZE - 1) & ~(uintptr_t)(SLAB_SIZE - 1);
    size_t lead = (size_t)(aligned - a);
    size_t tail = (size_t)((a + over) - (aligned + SLAB_SIZE));
    if (lead) munmap((void*)a, lead);
    if (tail) munmap((void*)(aligned + SLAB_SIZE), tail);
    GcSlab* s = (GcSlab*)aligned;
    s->allNext = sSlabAll;
    s->freeNext = NULL;
    s->used = 0;
    s->liveAfter = 0;
    s->magic = SLAB_MAGIC_UINT64;
    sSlabAll = s;
    /* whole-slab zero is the kernel's guarantee for MAP_ANONYMOUS
     * (recycled slabs keep their zeroing from sweep time) */
    return s;
}

/* the node's owning slab — valid ONLY for slab-born nodes (the
 * discriminator is n->size) */
static GcSlab* slab_of(GcNode* n) {
    GcSlab* s = (GcSlab*)((uintptr_t)n & ~((uintptr_t)SLAB_SIZE - 1));
    /* the account is corrupt if a small node predates the arena: that
     * cannot happen (the arena ships atomically), but the magic check
     * keeps the failure loud rather than silent */
    if (s->magic != SLAB_MAGIC_UINT64)
        m_fatal("corrupt slab header (non-slab node in slab accounting)");
    return s;
}

void* gc_alloc(GcType t, size_t size) {
    gc_env_init();
    GcNode* n;
    if (size <= SLAB_ALLOC_MAX) {
        size_t want = size; /* the ledger counts the exact payload —
                             * process.memoryUsage() outputs are
                             * transcript-pinned, padding never shows */
        size = (want + 15) & ~(size_t)15; /* keep the bump 16-aligned */
        /* the room check must subtract the header: the budget is
         * SLAB_SIZE - SLAB_HDR — the original let the last nodes of
         * a slab run 64 bytes past its allocation, straight into the
         * next slab's header (the boot m_object_set crash) */
        if (!sSlabCur || SLAB_SIZE - SLAB_HDR - sSlabCur->used < size) {
            sSlabCur = sSlabFreeList;
            if (sSlabCur) {
                sSlabFreeList = sSlabCur->freeNext;
                sSlabCur->freeNext = NULL;
                sSlabFreeCount--;
                /* a recycled slab MUST come back onto the every-slab
                 * chain, exactly as slab_new does at birth. The sweep
                 * walks sSlabAll; it unlinked this slab once to cache
                 * it, so without re-linking it stays tracked by no one —
                 * filled, abandoned, its nodes swept and freed, its
                 * 64 KiB backing never reclaimed nor reusable: every
                 * recycle leaks one slab backing forever (the
                 * storm-time RSS ratchet; visible via leak(1) on macOS,
                 * invisible to [gc slabs] because the slab is gone
                 * from the chain the trace counts) */
                sSlabCur->allNext = sSlabAll;
                sSlabAll = sSlabCur;
            } else {
                sSlabCur = slab_new();
            }
            sSlabCur->used = 0;
        }
        n = (GcNode*)((char*)sSlabCur + SLAB_HDR);
        n = (GcNode*)((char*)n + sSlabCur->used);
        sSlabCur->used += (uint32_t)size;
        size = want;
    } else {
        n = malloc(size);
        if (!n) m_fatal("out of memory");
    }
    n->next = sHead;
    n->type = (uint8_t)t;
    n->mark = 0;
    n->size = (uint32_t)size;
    sHead = n;
    sNodeCount++;
    sSinceCollect += size;
    sHeapBytes += size;
    if (sSinceCollect > sThreshold) sPending = 1;
    return n;
}

static void mark_push(GcNode* n) {
    if (n->mark) return;
    n->mark = 1;
    if (sMarkTop >= sMarkCap) {
        sMarkCap = sMarkCap ? sMarkCap * 2 : 4096;
        sMarkStack = realloc(sMarkStack, sMarkCap * sizeof *sMarkStack);
        if (!sMarkStack) m_fatal("out of memory (mark stack)");
    }
    sMarkStack[sMarkTop++] = n;
}

/* a known registry node: push without any fn dispatch (the vm-side
 * fn marker's fast path — breaking the mark_any<->fn mutual cycle) */
void gc_mark_node(void* payload) {
    if (payload) mark_push((GcNode*)payload);
}

void gc_mark_any(void* payload) {
    if (!payload) return;
    GcNode* n = (GcNode*)payload;
    if (n->type >= GC_COUNT) m_fatal("GC: corrupt node head (%d)", n->type);
    if (n->type == (uint8_t)GC_FN) {
        /* closures carry native flag state only vm.c can read; route */
        m_gc_mark_fn_payload(payload);
        return;
    }
    mark_push(n);
}

void gc_mark_v(uint64_t v64) {
    MValue v = (MValue)v64;
    uint64_t top = v & M_TOP_MASK;
    switch (top) {
        case M_TAG_PTR:   /* strings and boxed string handles */
        case M_TAG_OBJ:
        case M_TAG_ARR:
        case M_TAG_MAP:
        case M_TAG_SET:
        case M_TAG_BUFFER:
        case M_TAG_DATE:
        case M_TAG_PROMISE:
        case M_TAG_HASH:
        case M_TAG_CIPHER:
        case M_TAG_SYMBOL:
        case M_TAG_ARRAYBUFFER:
        case M_TAG_DATAVIEW:
        case M_TAG_TYPEDARRAY:
            gc_mark_any((void*)(uintptr_t)(v & M_PTR_PAYLOAD));
            break;
        case M_TAG_FN:
            m_gc_mark_fn_payload((void*)(uintptr_t)(v & M_PTR_PAYLOAD));
            break;
        default:
            break; /* numbers, null/undefined/true/false, uninitialized */
    }
}

static void trace_object(void* self) {
    MObject* o = self;
    for (uint32_t i = 0; i < o->count; i++) {
        gc_mark_v(o->props[i].key);
        gc_mark_v(o->props[i].val);
    }
    for (uint32_t i = 0; i < o->accCount; i++) {
        gc_mark_v(o->accs[i].key);
        gc_mark_v(o->accs[i].get);
        gc_mark_v(o->accs[i].set);
    }
    if (o->proto) gc_mark_any(o->proto);
}

static void trace_array(void* self) {
    MArray* a = self;
    for (uint32_t i = 0; i < a->len; i++) gc_mark_v(a->items[i]);
    if (a->idxAttrs) gc_mark_any(a->idxAttrs); /* the index-descriptor map */
    if (a->named) gc_mark_any(a->named);   /* engine-minted named keys */
}

static void trace_set(void* self) {
    MSet* s = self;
    /* WeakSet entries mark through: conservative liveness (the objects
     * stay while the set holds them); the containers' keys get the same
     * treatment through this tracer. */
    for (uint32_t i = 0; i < s->len; i++) gc_mark_v(s->items[i]);
    if (s->proto) gc_mark_any(s->proto); /* subclassed-native link */
    if (s->protoV != M_UNDEFINED) gc_mark_v(s->protoV); /* the runtime wire */
}

static void trace_map(void* self) {
    MMap* m = self;
    for (uint32_t i = 0; i < m->len; i++) {
        gc_mark_v(m->keys[i]);
        gc_mark_v(m->vals[i]);
    }
    if (m->proto) gc_mark_any(m->proto); /*   */
    if (m->protoV != M_UNDEFINED) gc_mark_v(m->protoV); /* the runtime wire */
}

static void trace_buffer(void* self) {
    MBuffer* b = self;
    if (b->data) gc_mark_any(b->data);
}

static void trace_dataview(void* self) {
    MDataView* d = self;
    if (d->buf) gc_mark_any(d->buf);
    if (d->named) gc_mark_any(d->named); /* the carrier store */
    if (d->proto) gc_mark_any(d->proto); /*   */
}

static void trace_typedarray(void* self) {
    MTypedArray* t = self;
    if (t->buf) gc_mark_any(t->buf);
    if (t->named) gc_mark_any(t->named); /* the carrier store */
    if (t->proto) gc_mark_any(t->proto); /*   */
}

static void trace_arraybuffer(void* self) {
    MArrayBuffer* b = self;
    if (b->named) gc_mark_any(b->named); /* the carrier store */
    if (b->proto) gc_mark_any(b->proto); /*   */
}

static void trace_promise(void* self) {
    MPromise* p = self;
    gc_mark_v(p->value);
    for (MReaction* r = p->reactions; r; r = r->next) gc_mark_any(r);
    if (p->allResults) gc_mark_any(p->allResults);
    if (p->named) gc_mark_any(p->named); /* the carrier store */
    if (p->proto) gc_mark_any(p->proto); /*   */
}

static void trace_reaction(void* self) {
    MReaction* r = self;
    gc_mark_v(r->onF);
    gc_mark_v(r->onR);
    gc_mark_v(r->target);
    if (r->customCap) {
        gc_mark_v(r->capResolve);
        gc_mark_v(r->capReject);
    }
    if (r->suspend) m_suspend_mark(r->suspend); /*   */
    if (r->thenableCall) {
        gc_mark_v(r->tnThen);
        gc_mark_v(r->tnThis);
        gc_mark_v(r->tnRes);
        gc_mark_v(r->tnRej);
    }
    if (r->finRecover) gc_mark_v(r->origValue);
}

void gc_collect(void) {
    if (sInGc) return;
    sInGc = 1;
    size_t beforeObjects = sNodeCount;

    /* roots: each enumerator marks directly */
    for (int i = 0; i < sRootCount; i++) sRoots[i]();

    /* drain: pop a node, trace children through its module tracer */
    while (sMarkTop) {
        GcNode* n = sMarkStack[--sMarkTop];
        if (sTracers[n->type]) sTracers[n->type](n);
    }

    /* weak-edge observation : the bits are final, the nodes all
     * allocated — the only instant a death can be observed safely */
    if (sPostMark) sPostMark();

    /* sweep */
    size_t freed = 0;
    size_t freedBytes = 0;
    /* the slab pass: reset the live counters first, count survivors
     * while walking, then reclaim the fully-dead slabs below */
    for (GcSlab* s = sSlabAll; s; s = s->allNext) s->liveAfter = 0;
    GcNode** link = &sHead;
    while (*link) {
        GcNode* n = *link;
        if (!n->mark) {
            *link = n->next;
            if (sFinalizers[n->type]) sFinalizers[n->type](n);
            freedBytes += n->size;
            if (n->size > SLAB_ALLOC_MAX) {
                free(n); /* malloc-born: return it */
            } else {
                /* slab-born: unlinked only — the slab reclaims at
                 * whole-slab granularity below */
            }
            sNodeCount--;
            freed++;
        } else {
            n->mark = 0;
            if (n->size <= SLAB_ALLOC_MAX) slab_of(n)->liveAfter++;
            link = &n->next;
        }
    }
    static size_t sCycles;
    sCycles++;
    /* the whole-slab reclamation: a slab with no survivors joined the
     * free list for the bump to reuse; partially-live slabs stay
     * untouched (their dead space waits for the slab to empty) */
    {
        GcSlab** sLink = &sSlabAll;
        size_t reclaimed = 0, pinned = 0, freedSlabs = 0;
        while (*sLink) {
            GcSlab* s = *sLink;
            if (s->liveAfter == 0 && s != sSlabCur) {
                *sLink = s->allNext;
                s->allNext = NULL;
                s->used = 0;
                if (sSlabFreeCount < SLAB_CACHE_MAX) {
                    /* keep a small reuse cache — enough to cover a
                     * cycle of bump traffic without malloc round trips */
                    memset((char*)s + SLAB_HDR, 0, SLAB_SIZE - SLAB_HDR);
                    s->freeNext = sSlabFreeList;
                    sSlabFreeList = s;
                    sSlabFreeCount++;
                    reclaimed++;
                } else {
                    /* everything beyond the cache returns to the kernel.
                     * plain free() can never do that on static-musl
                     * builds (the allocator never hands pages back);
                     * munmap collapses RSS and VmSize for real */
                    munmap(s, SLAB_SIZE);
                    freedSlabs++;
                }
            } else {
                if (s != sSlabCur) pinned++;
                sLink = &s->allNext;
            }
        }
        if (sTrace) {
            size_t all = 0;
            for (GcSlab* s = sSlabAll; s; s = s->allNext) all++;
            fprintf(stderr,
                    "[gc slabs] cycle %zu: cached %zu, freedToOs %zu, "
                    "pinned %zu, all %zu, freeList %d\n",
                    sCycles, reclaimed, freedSlabs, pinned, all,
                    sSlabFreeCount);
        }
    }
    sSinceCollect = 0;
    sPending = 0;
    sHeapBytes -= freedBytes;
    sHeapUsed = sHeapBytes; /* what survived is the live set */
    sSweptOnce = 1;

    if (sTrace)
        fprintf(stderr,
                "[gc] cycle %zu: freed %zu of %zu nodes, %zu live\n",
                sCycles, freed, beforeObjects, sNodeCount);
    sInGc = 0;
}

void gc_safe_point(void) {
    if (!sEnabled || !sPending || sInGc) return;
    gc_collect();
}

void gc_boot(void) {
    gc_env_init();
    /* value-space tracers live here (structs visible from gc.c) */
    gc_set_tracer(GC_OBJ, trace_object);
    gc_set_tracer(GC_ARR, trace_array);
    gc_set_tracer(GC_SET, trace_set);
    gc_set_tracer(GC_MAP, trace_map);
    gc_set_tracer(GC_BUFFER, trace_buffer);
    gc_set_tracer(GC_DATAVIEW, trace_dataview);
    gc_set_tracer(GC_TYPEDARRAY, trace_typedarray);
    gc_set_tracer(GC_ARRAYBUFFER, trace_arraybuffer);
    /* GC_ARRAYBUFFER: ordered before this point had no outbound refs —
     * the leaves need no tracer */
    gc_set_tracer(GC_PROMISE, trace_promise);
    gc_set_tracer(GC_REACTION, trace_reaction);
    /* leaves (GC_STRING, GC_SYMBOL, GC_DATE, GC_HASH, GC_CIPHER) need no
     * tracer; finalizers are registered by the owning modules */
    vm_gc_boot();
    object_gc_boot();
    modules_gc_boot();
    timer_gc_boot();
    events_gc_boot();
    net_gc_boot();
    host_gc_boot();
    m_fetch_gc_boot(); /*  the streaming body slots */
    m_eventsource_gc_boot(); /*  the SSE slots */
    m_ws_gc_boot(); /*  the WS connection slots */
    stdin_gc_boot(); /*  the stdin object + readline consumer contexts */
}
