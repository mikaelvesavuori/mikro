#ifndef MIKRO_HOST_H
#define MIKRO_HOST_H

#include "common.h"
#include "value.h"
#include "object.h"

#include <limits.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

/* The resolved own-binary path — one implementation shared by the
 * spawnSelf re-exec (host.c) and process.execPath (vm-boot.c):
 * realpath("/proc/self/exe") on Linux, the _NSGetExecutablePath +
 * realpath law on Darwin. Returns 0 on success, -1 when unresolvable;
 * `out` must be PATH_MAX-sized. A boot-time constant per process. */
static inline int host_self_path(char* out, size_t outlen) {
#if defined(__linux__)
    (void)outlen; /* realpath resolves into a PATH_MAX-sized buffer */
    return realpath("/proc/self/exe", out) ? 0 : -1;
#elif defined(__APPLE__)
    char raw[PATH_MAX];
    uint32_t size = sizeof(raw);
    (void)outlen; /* realpath resolves into a fixed buffer on Darwin */
    if (_NSGetExecutablePath(raw, &size) != 0) return -1;
    if (!realpath(raw, out)) return -1; /* out must be PATH_MAX-sized */
    return 0;
#else
    (void)out; (void)outlen;
    return -1;
#endif
}

/*
 * The global environment, as frozen values rather than parse-time special
 * cases: each global is a real object whose properties are constants or
 * native function *values*. The compiler only learns the table of names
 * (`host_globals`); the VM materializes the objects at startup. That makes
 * `Math.max` passable, `typeof console` plain, and `Math.PI` a property
 * read instead of a call-only hack.
 */

/* the merged native index space: the VM concatenates these tables in this
 * exact order, so bytecode MFN_NATIVE indexes are stable across builds */
typedef enum {
    MREG_CONSOLE,      /* console.log … */
    MREG_PROCESS_STREAMS, /* the stdout/stderr write natives (hidden)  */
    MREG_MODULE_PACKAGE, /* node:module — createRequire, isBuiltin   */
    MREG_MATH,         /* Math.abs … */
    MREG_JSON,         /* JSON.parse / stringify */
    MREG_OBJECT,       /* Object statics: keys/values/defineProperty/… */
    MREG_OBJECT_CTOR,  /* the Object constructor itself (exactly 1 entry) */
    MREG_ARGUMENTS_GUARD, /* the strict-callee poison accessor fns */
    MREG_ARRAY_CTOR,  /* new Array(n)/Array(...) — native ctor fn  */
    MREG_ARRAY_STATIC, /* Array.isArray */
    MREG_ARRAY,        /* receiver: push/pop/map/… */
    MREG_STRING,       /* receiver: slice/trim/… */
    MREG_ERROR,        /* native constructors: Error */
    MREG_ERROR_TYPE,   /* native constructors: TypeError */
    MREG_ERROR_RANGE,  /* native constructors: RangeError */
    MREG_ERROR_SYNTAX, /* native constructors: SyntaxError */
    MREG_ERROR_REF,    /* native constructors: ReferenceError */
    MREG_ERROR_EVAL,   /* native constructors: EvalError */
    MREG_ERROR_URI,    /* native constructors: URIError */
    MREG_ERROR_AGGREGATE, /* native constructors: AggregateError */
    MREG_ERROR_METHODS, /* receiver: toString (the family's shared face) */
    MREG_SET_CTOR,     /* native constructor: Set (exactly 1 entry)     */
    MREG_SET_METHODS,  /* receiver: add/has/delete/clear                */
    MREG_MAP_CTOR,     /* native constructor: Map (exactly 1 entry)     */
    MREG_MAP_METHODS,  /* receiver: get/set/has/delete/clear/keys/…     */
    MREG_STRING_CTOR,  /* String(v) global ctor (exactly 1 entry)       */
    MREG_NUMBER_CTOR,  /* Number(v) global ctor (exactly 1 entry)       */
    MREG_NUMBER_METHODS,/* receiver: toString(radix)                     */
    MREG_DATE_CTOR,    /* Date() global ctor (exactly 1 entry)          */
    MREG_DATE_STATICS, /* statics: now()                                 */
    MREG_DATE_METHODS, /* receiver: toISOString()                        */
    MREG_BUFFER_CTOR,  /* Buffer global ctor — always throws (Mikro profile) */
    MREG_BUFFER_STATICS,/* statics: from(string, "utf8")                */
    MREG_BUFFER_METHODS,/* receiver: toString()/subarray()/equals()       */
    MREG_PROCESS,      /* process.pid / process.kill(pid, sig) / nextTick */
    MREG_QUEUEMICROTASK, /* the queueMicrotask global (promise lane) */
    MREG_PROMISE_CTOR, /* Promise(executor) (exactly 1 entry)           */
    MREG_PROMISE_STATICS,/* statics: resolve / all                        */
    MREG_MAP_STATIC,   /* statics: Map.groupBy (  reliability sweep) */
    MREG_PROMISE_METHODS,/* receiver: then / catch / finally             */
    MREG_PROMISE_INTERNAL,/* internal natives: collect/resolve/reject     */
    MREG_SYMBOL_CTOR,  /* the Symbol function itself (exactly 1 entry)  */
    MREG_SYMBOL_STATICS, /* Symbol.for / Symbol.keyFor                    */
    MREG_SYMBOL_METHODS,/* receiver: toString/valueOf/description        */
    MREG_FS,           /* node:fs sync natives (exactly the supported row) */
    MREG_FS_PROMISES,  /* node:fs/promises natives                        */
    MREG_PATH,         /* node:path                                        */
    MREG_CRYPTO,       /* node:crypto                                      */
    MREG_HASH,         /* Hash receiver methods: update / digest          */
    MREG_DIRENT,       /* Dirent receiver methods: isFile / isDirectory   */
    MREG_HANDLE,       /* FileHandle receiver methods                     */
    MREG_STAT,         /* Stats receiver methods: isFile / isDirectory    */
    MREG_WEAKSET_CTOR, /* WeakSet global ctor (exactly 1 entry)           */
    MREG_WEAKSET_METHODS,/* receiver: has / add / delete (objects only)    */
    MREG_WEAKMAP_CTOR,  /* WeakMap global ctor (exactly 1 entry)          */
    MREG_WEAKMAP_METHODS,/* receiver: get/set/has/delete (objects only)   */
    MREG_GLOBALTHIS,    /* the global object (populated by vm.c's init)   */
    MREG_SETTIMEOUT,   /* setTimeout global fn (exactly 1 entry)           */
    MREG_CLEARTIMEOUT, /* clearTimeout global fn (exactly 1 entry)         */
    MREG_TIMER,        /* Timer receiver methods: unref                   */
    MREG_NUMBER_STATICS,/* statics: isFinite, isNaN, parseInt, parseFloat */
    MREG_REGEXP_CTOR,  /* RegExp global ctor (exactly 1 entry)            */
    MREG_REGEXP_METHODS,/* receiver: test / exec                          */
    MREG_REGEXP_SYMBOL_METHODS,/* receiver: @@match/@@replace/@@search/@@split  */
    MREG_PARSE_INT,    /* parseInt global fn (exactly 1 entry)            */
    MREG_PARSE_FLOAT,  /* parseFloat global fn (exactly 1 entry)          */
    MREG_SETINTERVAL,  /* setInterval global fn (one-shot semantics)      */
    MREG_CLEARINTERVAL,/* clearInterval global fn                         */
    MREG_SETIMMEDIATE, /* setImmediate global fn (1 entry)                 */
    MREG_CLEARIMMEDIATE,/* clearImmediate global fn (1 entry)               */
    MREG_URL_CTOR,     /* URL global ctor (exactly 1 entry)               */
    MREG_URL_METHODS,  /* receiver: toString                              */
    MREG_URLSEARCHPARAMS_CTOR,   /* URLSearchParams global ctor           */
    MREG_URLSEARCHPARAMS_METHODS,/* receiver: get/set/has/delete/…        */
    MREG_URL_MODULE,   /* node:url module fns: fileURLToPath…             */
    MREG_OS_NATIVES,   /* node:os module fns                              */
    MREG_ENCODE_URI_C, /* encodeURIComponent global fn                    */
    MREG_DECODE_URI_C, /* decodeURIComponent global fn                    */
    MREG_BUFFER_MODULE,/* node:buffer module (Buffer re-exported; 0 own)  */
    MREG_EVENTS_CTOR,  /* EventEmitter native ctor (exactly 1 entry)      */
    MREG_EVENTS_METHODS,/* receiver: on/once/off/removeListener/…         */
    MREG_CIPHER_METHODS,/* receiver: update/final/getAuthTag/setAuthTag/setAAD */
    MREG_SERVER_METHODS,/* receiver: listen/close/address                  */
    MREG_RES_METHODS,  /* receiver: setHeader/writeHead/write/end          */
    MREG_REQ_METHODS,  /* receiver: on (eager buffered-body delivery)       */
    MREG_NET_MODULE,   /* node:net (createServer, Server, Socket, …)       */
    MREG_SOCK_METHODS, /* receiver: connect/write/end/destroy/setEncoding   */
    MREG_HTTP_MODULE,  /* node:http (createServer, Server, IncomingMessage, ServerResponse) */
    MREG_HTTPS_MODULE, /* node:https stubs (createServer/createSecureServer throw) */
    MREG_HTTP2_MODULE, /* node:http2 stubs (createSecureServer throws)     */
    MREG_TLS_MODULE,   /* node:tls stubs (connect/createConnection throw)   */
    MREG_CHILD_PROCESS,/* node:child_process stubs (spawn throws)           */
    MREG_FN_BASE,      /* Function.prototype.bind                        */
    MREG_ISNAN,        /* global isNaN (ToNumber then NaN check)          */
    MREG_RESPONSE_METHODS, /* receiver: text/json/arrayBuffer            */
    MREG_BODY_METHODS,   /* receiver: body.next / @@asyncIterator (0007)   */
    MREG_HEADERS_CTOR,  /* Headers global ctor                            */
    MREG_HEADERS_METHODS, /* receiver: set/get                             */
    MREG_CONTROLLER_CTOR, /* AbortController global ctor                   */
    MREG_CONTROLLER_METHODS, /* receiver: abort                           */
    MREG_FETCH,         /* global fetch (blocking HTTP/1.x)                */
    MREG_DNS,           /* node:dns namespace (carries .promises only)     */
    MREG_DNS_PROMISES,  /* dns/promises: resolveMx                          */
    MREG_BOOLEAN,       /* global Boolean(v) (ToBoolean)                    */
    MREG_BOOLEAN_METHODS, /* receiver: toString                             */
    MREG_NUMBER_GLOBAL, /* bare number globals (NaN, Infinity) — 0 entries */
    MREG_ISFINITE,      /* global isFinite (ToNumber + finite test)          */
    MREG_ENCODE_URI,    /* global encodeURI (reserved chars stay literal)     */
    MREG_DECODE_URI,    /* global decodeURI (reserved escapes stay encoded)   */
    MREG_STRING_STATICS,/* String ctors: fromCharCode / fromCodePoint / raw    */
    MREG_TEXTDECODER_CTOR,   /* TextDecoder global ctor (1 entry)        */
    MREG_TEXTDECODER_METHODS,/* receiver: decode                          */
    MREG_TEXTENCODER_CTOR,   /* TextEncoder global ctor (1 entry)        */
    MREG_TEXTENCODER_METHODS,/* receiver: encode                         */
    MREG_BTOA,              /* global btoa (  entry)            */
    MREG_ATOB,              /* global atob (  entry)            */
    MREG_DOMEXCEPTION_CTOR, /* DOMException global ctor (1 entry)        */
    MREG_STRUCTURED_CLONE,  /* global structuredClone fn (1 entry)       */
    MREG_UTIL,              /* node:util module fns: format, inspect     */
    MREG_ITER_BUILTINS,      /* intrinsic @@iterator fns: array/set/map/str */
    MREG_GEN_METHODS,        /* generator faces: next/return/throw/self  */
    MREG_WREF_CTOR,          /* WeakRef global ctor (exactly 1 entry) */
    MREG_WREF_METHODS,       /* receiver: deref                              */
    MREG_FREG_CTOR,          /* FinalizationRegistry global ctor (1 entry)   */
    MREG_FREG_METHODS,       /* receiver: register / unregister              */
    MREG_EVENTSOURCE_CTOR,   /* EventSource global ctor (1 entry, 0008)        */
    MREG_EVENTSOURCE_METHODS,/* receiver: close/addEventListener/removeEventListener (+ hidden tick) */
    MREG_WS_METHODS,         /* receiver: the WebSocket connection object's methods (0009) */
    /* — the typed-array tier. New segments are appended after
     * MREG_WS_METHODS so existing segment offsets keep their meaning
     * (the registry order is locked: bytecode stores native indexes). */
    MREG_ARRAYBUFFER_CTOR,  /* ArrayBuffer global ctor (1 native)             */
    MREG_ARRAYBUFFER_STATICS, /* ArrayBuffer.isView                          */
    MREG_INT8_CTOR,          /* the 9 concrete typed-array ctors, in
                                declaration order (Int8..Float64): each a
                                native calling the shared impl with its
                                kind — offsets are fixed */
    MREG_UINT8_CTOR,
    MREG_UINT8CLAMPED_CTOR,
    MREG_INT16_CTOR,
    MREG_UINT16_CTOR,
    MREG_INT32_CTOR,
    MREG_UINT32_CTOR,
    MREG_FLOAT32_CTOR,
    MREG_FLOAT64_CTOR,
    MREG_TYPEDARRAY_SHARED,  /* receiver: the shared %TypedArray% prototype —
                                every concrete ctor's instances get these */
    MREG_TYPEDARRAY_STATICS, /* from/of — resolved per receiver ctor        */
    MREG_DATAVIEW_CTOR,      /* DataView global ctor (1 native)              */
    MREG_TA_INTRINSIC,   /* the abstract %TypedArray% intrinsic (1 native)   */
    MREG_TA_GETTERS,     /* the shared proto's accessors: the four figure
                            getters + the @@toStringTag brand check         */
    MREG_DATAVIEW_METHODS,   /* the get/set accessors + buffer/byteLength    */
    MREG_ARRAYBUFFER_METHODS, /* receiver: slice                              */
    MREG_FN_TOSTRING,   /*  Function.prototype.toString (1 native)   */
    MREG_AB_GETTERS,    /* ArrayBuffer.prototype's accessors: get byteLength,  */
                        /* get detached (profile law: nothing detaches) */
    MREG_DV_GETTERS,    /* DataView.prototype's accessors: get buffer /
                           get byteLength / get byteOffset                  */
    /* new segments always append, so existing offsets never move */
    MREG_ITERATOR,         /* the Iterator abstract ctor — always throws,
                             + the %Iterator.prototype% accessor pair
                             residents (get/set constructor,
                             get/set [Symbol.toStringTag]) */
    MREG_ITERATOR_STATICS, /* the Iterator global's statics: from, concat     */
    MREG_ITERATOR_METHODS, /* %Iterator.prototype%: reduce…flatMap + @@dispose */
    MREG_ITER_HELPER_METHODS, /* %IteratorHelper%.next / .return           */
    MREG_WRAP_ITER_METHODS,   /* %WrapForValidIterator%.next / .return      */
    /* — the ES2026 Uint8Array base64/hex tier — */
    MREG_UINT8_STATICS,   /* the Uint8Array global's own statics: fromBase64/fromHex */
    MREG_UINT8_METHODS,   /* %Uint8Array.prototype%'s own members: toBase64/setFromBase64/toHex/setFromHex */
    /* — the ES2026 riders tier — */
    MREG_ERROR_STATICS,   /* the Error global's own statics: isError */
    MREG_REGEXP_STATICS,  /* the RegExp global's own statics: escape */
    MREG_REGEXP_FACE_GETTERS, /*  the RegExp.prototype accessor
                                 getters — source/flags/the five booleans
                                 + hasIndices (the internal-slot law rides
                                 the hidden \x01rw word; user shadows on
                                 the prototype are honored by the Get) */
    MREG_FROMASYNC_INTERNAL, /* Array.fromAsync's bound internal natives: faStep/faValue/faAbrupt/faWrapNext/faWrapReturn */
    MREG_FN_STRATUM, /*  the internal Function stratum — [0] the
                        %Function.prototype% body (callable, returns
                        undefined, not constructable), [1] the refused
                        intrinsic body (%Function% and the family ctors:
                        call throws the eval-family refusal), [2] the
                        restricted-properties thrower (get/set arguments
                        and caller) — none of it exposed as a global */
    MREG_CONTAINER_SIZE_GETTERS, /*  the spec size accessors —
                                    [0] Map.prototype's get size,
                                    [1] Set.prototype's get size — the
                                    internal-slot brand-check getters;
                                    own-key planted in node's order */
    MREG_OBJECT_DUNDER, /*  the B.2.2.1 __proto__ accessor pair on
                           %Object.prototype% —
                           [0] get __proto__ (getter),
                           [1] set __proto__ (setter) */
    MREG_PROMISE_SPECIES, /* the %Promise%[Symbol.species] own
                           accessor (node:
                           get → this, {e:false,c:true}, own symbol,
                           after all string keys) —
                           the same intrinsic accessor on every
                           species-carrying carrier —
                           [0] Promise, [1] Array, [2] Map, [3] Set,
                           [4] RegExp, [5] ArrayBuffer,
                           [6] the abstract %TypedArray% intrinsic
                           (the kind ctors inherit through) */
    /* — the compat-additions tier (0.1.7): appended, so existing segment
     * offsets keep their meaning (the registry order is locked) — */
    MREG_SIGNAL_CTOR,    /* AbortSignal global ctor (1 native; call/new throws) */
    MREG_SIGNAL_STATICS, /* the ctor's own statics: abort, timeout       */
    MREG_SIGNAL_INTERNAL,/* hidden: timeoutFire (the one-shot timer body) —
                            not planted as a static                        */
    MREG_PERFORMANCE,    /* the performance global (plain object; now)    */
    /* — the stdin/readline tier: appended, so existing segment offsets
     * keep their meaning (the registry order is locked) — */
    MREG_STDIN,          /* process.stdin natives: on/addListener/once (flow-on-attach) + setEncoding/pause/resume */
    MREG_READLINE,       /* node:readline — createInterface              */
    MREG_READLINE_PROMISES, /* node:readline/promises — createInterface  */
    MREG_READLINE_METHODS,  /* Interface methods (question/prompt/…/next/asyncIterator) */
    MREG_COUNT
} MRegId;

const MNativeEntry* m_container_size_getters(uint32_t* count); /*   */
const MNativeEntry* m_object_dunder_getters(uint32_t* count); /*   */
const MNativeEntry* m_promise_species_getters(uint32_t* count); /*   */
const MNativeEntry* m_registry_table(MRegId id, uint32_t* count);

/* global constants are numbers only (Math.PI, Math.E) */
typedef struct {
    const char* name;
    double num;
} HostConst;

typedef struct {
    const char* name;
    MRegId natives;         /* methods come from this registry table */
    const HostConst* consts; /* numeric constants, may be null */
    uint32_t constCount;
    int isCtor;             /* 1: the global's value is the native con-
                               structor itself (Error), not an object;
                               2: bare number global — value is consts[0].num */
    MRegId staticRegs;      /* registry segment with statics (ignored
                               when staticCount == 0) */
    uint32_t staticCount;   /* statics to attach (ctor globals only)   */
} HostGlobal;

/* stable order: indexes are baked into bytecode (OP_GET_GLOBAL a = index) */
const HostGlobal* host_globals(uint32_t* count);

/* -1 when the name isn't a global */
int host_global_index(const char* name);

/* well-known symbol names — vm.c installs each as a fresh identity
 * data property on the Symbol function (desc "Symbol.<name>", spec) */
const char* const* m_symbol_wellknowns(uint32_t* count);

/* The script's argv as mikro materializes it for the `process` global and
 * for `import.meta.url`: argv[0]=runtime, argv[1]=bundle path as passed on
 * the command line, argv[2:]=script args. Borrowed pointers to main's
 * argv — valid for the life of the process. */
void m_host_set_script_argv(const char* const* argv, int argc);
void m_host_perf_boot(double bootMonoMs);
int m_script_argc(void);
const char* m_script_arg(int i);

#endif
