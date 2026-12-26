#!/usr/bin/env python3
"""statics-census — the one-shot process law, enforced.

mikro is a one-shot process: every mutable static is boot state — the GC
graph, the registry segments, the intrinsic singletons, the iterator
symbol identities, the loop's fd tables. That is a *law*, not an
accident: a static that carries runtime state pins the runtime to
exactly one boot per process, so an added one is a design event, not a
grunt edit.

This lint is the checkable version of the law. For every `static`
object in src/**/*.c it decides:

  * state static — a static that carries runtime state. Detected when
    (a) the file stores through it anywhere outside the declaration
    line (a plain store, ++/--, compound stores; sinks and member
    fields like `x->done` do not count), or (b) its initializer is not
    a literal table/string — a seed (`= 0`, `= NULL`, a fn-ptr arm, or
    no seed at all) means something writes it later, per-boot.
  * read-only table — everything else: literal-initialized and never
    stored through, const or not. The registry/native tables live
    here; a read-only table needs no census entry and no reason.

Both directions are loud: a state static missing from CENSUS fails
("add it with a reason"); a CENSUS entry nothing detects fails (the
list can never rot — the include-lint allowlist lesson). The census
keys on (file, name): same-named locals in one file share one entry,
and a reason there covers the family.

Note on scope: a literal-initialized table passed by address is not
classified as state even if the callee could write through it — the
census enforces declared intent (constant-shaped tables); a table that
actually writes into itself through a helper is a code smell the byte
oracle will catch long before this lint does.

Usage: tools/statics-census.py       (cwd = repo root; exit 0 = clean)
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "src"

# ------------------------------------------------------------------------
# The inventory. Every line: ("<file>", "<name>"): "<why it is boot state>"
# A missing entry fails ("add it with a reason"); an entry nothing
# detects fails ("stale"). Reasons are one line of *why*, not a type
# description.
# ------------------------------------------------------------------------

CENSUS = {
    # crypto — lazy-init tables and arm dispatch
    ("src/crypto/aes.c", "gf_log"): "GF(2^8) tables built on first AEAD use (gf_ready gate)",
    ("src/crypto/aes.c", "gf_ready"): "one-shot lazy-init gate for the GF tables",
    ("src/crypto/aes.c", "gf_exp"): "GF(2^8) tables built on first AEAD use (gf_ready gate)",
    ("src/crypto/aes.c", "sbox"): "AES S-box pair built on first AEAD use (sbox_ready gate)",
    ("src/crypto/aes.c", "inv_sbox"): "AES S-box pair built on first AEAD use (sbox_ready gate)",
    ("src/crypto/aes.c", "sbox_ready"): "one-shot lazy-init gate for the S-box pair",
    ("src/crypto/hash.c", "md5_table"): "MD5 T-table built on first use (md5_table_ready gate)",
    ("src/crypto/hash.c", "md5_table_ready"): "one-shot lazy-init gate for the MD5 T-table",
    ("src/crypto/hash.c", "sha256_block"): "runtime arm64 dispatch: fn-ptr retargets off sha256_block_dispatch",

    # engine — value
    ("src/engine/value.c", "sKeyIntern"): "the interned key tier's resident short-ascii keys (first use, root-marked)",
    ("src/engine/value.c", "sKeyInternFull"): "the interned key tier's capacity gate (falls back to fresh mints)",

    # engine — compile
    ("src/engine/compile-pattern.c", "counter"): "per-boot PNode id counter (pattern identity)",
    ("src/engine/compile.c", "sInMintAppend"): "prog_append_family_mints re-entrancy gate (one-shot leak law)",
    ("src/engine/lex.c", "gUnitsBuf"): "grow-only literal-decode scratch (string/template cooked lane); contents consumed into managed strings before the next token scan — the hot path must not churn the C heap",
    ("src/engine/lex.c", "gUnitsCap"): "capacity ledger for the literal-decode scratch (kept for process life, never shrinks)",
    ("src/engine/lex.c", "gIdBuf"): "grow-only identifier-encode scratch; the returned token copies the exact n+1 bytes out — process-lifetime reuse kills the per-token 256 KB malloc",
    ("src/engine/lex.c", "gIdCap"): "capacity ledger for the identifier-encode scratch (kept for process life, never shrinks)",

    # engine — GC graph (exact roots, one sweeper per process)
    ("src/engine/gc.c", "sEnabled"): "MIKRO_GC_EAGER toggle read at boot+cycle",
    ("src/engine/gc.c", "sSlabAll"): "every heap slab (the whole-slab reclamation walk)",
    ("src/engine/gc.c", "sSlabCur"): "the bump cursor's slab (small-node arena)",
    ("src/engine/gc.c", "sSlabFreeList"): "recycled empty slabs (small-node arena)",
    ("src/engine/gc.c", "sFinalizers"): "per-kind finalizer registry (gc_boot)",
    ("src/engine/gc.c", "sHeapBytes"): "allocation ledger for the threshold decision",
    ("src/engine/gc.c", "sHeapUsed"): "live-byte accounting across cycles",
    ("src/engine/gc.c", "sHead"): "the GC node list — the one heap graph root",
    ("src/engine/gc.c", "sInGc"): "never-mid-callback reentrancy gate",
    ("src/engine/gc.c", "sMarkStack"): "mark stack grown per cycle, kept for reuse",
    ("src/engine/gc.c", "sMarkTop"): "mark stack fill level",
    ("src/engine/gc.c", "sMarkCap"): "mark stack capacity",
    ("src/engine/gc.c", "sNodeCount"): "node census for the threshold decision",
    ("src/engine/gc.c", "sPending"): "a collection is requested before the next safe point",
    ("src/engine/gc.c", "sPostMark"): "vm's post-mark hook (tracer registration face)",
    ("src/engine/gc.c", "sRoots"): "the exact-roots table — every live root name lives here",
    ("src/engine/gc.c", "sRootCount"): "exact-roots table fill level",
    ("src/engine/gc.c", "sSinceCollect"): "bytes since the last sweep",
    ("src/engine/gc.c", "sSweptOnce"): "exit-path first-sweep gate",
    ("src/engine/gc.c", "sThreshold"): "growth-per-cycle trigger, retargetable via env",
    ("src/engine/gc.c", "sTrace"): "tracing on/off latch",
    ("src/engine/gc.c", "sTracers"): "per-kind tracer registry (gc_boot)",
    ("src/engine/gc.c", "sCycles"): "cycle counter (the gc() debug face)",
    ("src/engine/gc.c", "done"): "gc_boot one-shot gate",

    # engine — object strata
    ("src/engine/obj-array.c", "cached"): "@@unscopables literal minted once per boot",
    ("src/engine/obj-date.c", "k"): "per-boot month-name string singleton",
    ("src/engine/obj-mapset.c", "sKeep"): "WeakRef keep-alive scratch set between sweeps",
    ("src/engine/obj-mapset.c", "sKeepN"): "WeakRef keep-alive scratch fill level",
    ("src/engine/obj-mapset.c", "sKeepCap"): "WeakRef keep-alive scratch capacity",
    ("src/engine/obj-mapset.c", "sWeakHead"): "WeakMap/WeakSet death-watch list (the eager-mode tier walks it)",
    ("src/engine/obj-promise.c", "sJobsHead"): "microtask queue head (the promise engine)",
    ("src/engine/obj-promise.c", "sJobsTail"): "microtask queue tail (the promise engine)",
    ("src/engine/obj-promise.c", "sNextTickHead"): "nextTick queue head (the two-lane ordering)",
    ("src/engine/obj-promise.c", "sNextTickTail"): "nextTick queue tail (the two-lane ordering)",
    ("src/engine/obj-promise.c", "sJobsPending"): "live-microtask count for the quiescence exit",
    ("src/engine/obj-promise.c", "sUnhandledCount"): "unhandled-rejection ledger (the process exit code)",
    ("src/engine/obj-regexp.c", "key"): "per-boot symbol/species key singletons",
    ("src/engine/obj-regexp.c", "proto"): "per-boot intrinsic prototype singletons",
    ("src/engine/obj-regexp.c", "sFlagScratch"): "flag-string scratch ring (compiled pattern faces)",
    ("src/engine/obj-regexp.c", "sFlagScratchIdx"): "scratch ring cursor",
    ("src/engine/obj-structured-clone.c", "armed"): "clone-arm re-entrancy gate",
    ("src/engine/obj-structured-clone.c", "proto"): "per-boot intrinsic prototype singletons",
    ("src/engine/obj-structured-clone.c", "urlP"): "per-boot URLSearchParams/Headers prototype singletons",
    ("src/engine/obj-structured-clone.c", "uspP"): "per-boot URLSearchParams prototype singleton",
    ("src/engine/obj-structured-clone.c", "hdrP"): "per-boot Headers prototype singleton",
    ("src/engine/obj-structured-clone.c", "errP"): "per-boot DOMException prototype singleton",
    ("src/engine/object.c", "sSymbolId"): "Symbol() identity counter — per-boot uniqueness",
    ("src/engine/object.c", "sSymReg"): "well-known symbol registry (boot table)",
    ("src/engine/value.c", "k"): "per-boot singleton string keys (ToNumber/ToString faces)",
    ("src/engine/value.c", "sExternalBytes"): "external-allocation ledger fed by io buffers",

    # engine — VM (registry, intrinsics, caches)
    ("src/engine/vm.c", "sAsyncIteratorBaseProto"): "%AsyncFromSyncIteratorPrototype% intrinsic",
    ("src/engine/vm.c", "sBootArrIter"): "the boot iterator-symbol identity (per-realm @@)",
    ("src/engine/vm.c", "sBootStrIter"): "the boot iterator-symbol identity (per-realm @@)",
    ("src/engine/vm.c", "sFnPropCount"): "FnProp registry fill level (class-props records)",
    ("src/engine/vm.c", "sFnPropIndex"): "mfn->FnProp index probe (fast registry lookup)",
    ("src/engine/vm.c", "sFnPropIndexInit"): "one-shot init gate for the FnProp index",
    ("src/engine/vm.c", "sFnProps"): "the FnProp side registry (class records, one-shot bound)",
    ("src/engine/vm.c", "sGcVm"): "the one VM pointer for GC roots",
    ("src/engine/vm.c", "sIterProtos"): "intrinsic iterator prototype table",
    ("src/engine/vm.c", "sIteratorBaseProto"): "%IteratorPrototype% intrinsic",
    ("src/engine/vm.c", "sIteratorHelperProto"): "%IteratorHelperPrototype% intrinsic",
    ("src/engine/vm.c", "sNameKey"): "the call-site name cache (receiver keys)",
    ("src/engine/vm.c", "sNameLidx"): "name cache lane (lvalue index)",
    ("src/engine/vm.c", "sNameReg"): "name cache lane registry",
    ("src/engine/vm-boot.c", "sNativeCount"): "total registry natives (segment sum)",
    ("src/engine/vm-boot.c", "sNativeFns"): "the flattened native function table (registry mint)",
    ("src/engine/vm.c", "sObjectProtoObj"): "canonical Object.prototype singleton",
    ("src/engine/vm.c", "sPlainProtoCount"): "plain-proto cache fill level",
    ("src/engine/vm.c", "sPlainProtos"): "receiver-kind plain prototype cache",
    ("src/engine/vm.c", "sRegExpIterProto"): "%RegExpStringIteratorPrototype% intrinsic",
    ("src/engine/vm-boot.c", "sSeg"): "registry per-segment intrinsic records",
    ("src/engine/vm-boot.c", "sSegOff"): "registry segment offsets (the lookup lane)",
    ("src/engine/vm-boot.c", "sSegsInited"): "one-shot segment-init gate",
    ("src/engine/vm.c", "sTaIntrinsic"): "%TypedArray% intrinsic face",
    ("src/engine/vm.c", "sTaSharedProto"): "typed-array shared prototype",
    ("src/engine/vm.c", "sVMForKey"): "the VM for symbol-key minting (boot context)",
    ("src/engine/vm.c", "sWrapForValidIterProto"): "%WrapForValidIteratorPrototype% intrinsic",
    ("src/engine/vm.c", "s_kp_cache"): "kind->prototype cache (receiver dispatch)",
    ("src/engine/object.c", "sKpsWant"): "kind-per-kind singleton chain: memoized want-name (the index lookup is boot-constant)",
    ("src/engine/object.c", "sKpsGi"): "kind-per-kind singleton chain: memoized global index (boot-constant)",
    ("src/engine/vm.c", "s_wp"): "kind->wire-name table (immutable after boot fill)",
    ("src/engine/vm.c", "cache"): "well-known symbol mint cache",
    ("src/engine/vm-boot.c", "done"): "init_runtime one-shot gate",
    ("src/engine/vm.c", "iterSym"): "@@iterator boot identity (per-realm symbol)",
    ("src/engine/vm.c", "aiSym"): "@@asyncIterator boot identity (per-realm symbol)",
    ("src/engine/vm-props.c", "iterSymTA"): "@@iterator identity for the typed-array lane",
    ("src/engine/vm.c", "kCache"): "symbol mint cache (name interning lane)",
    ("src/engine/vm.c", "n"): "symbol mint cache fill level",
    ("src/engine/vm.c", "cached"): "prototype singleton caches",
    ("src/engine/vm.c", "m_for_of_record_keys"): "the for-of record shape keys (singletons)",
    ("src/engine/vm.c", "m_for_of_record_keys_ready"): "one-shot gate for the record shape keys",
    ("src/engine/vm.c", "tpSym"): "@@toStringTag identity (per-realm symbol)",

    # the extern-shared boot state (cross-TU singletons, extern via
    # vm-internal.h / object-internal.h — same law, no `static` keyword)
    ("src/engine/vm.c", "sHandlers"): "the throw-handler table (HANDLERS_MAX LIFO) — suspension rebuilds its window",
    ("src/engine/vm.c", "nHandlers"): "handler-stack top",
    ("src/engine/obj-buffer.c", "sExternalBytes"): "external-allocation ledger (ArrayBuffer backing stores)",
    ("src/engine/obj-promise.c", "sUnhandledHead"): "unhandled-rejection ledger list (append-only, creation order)",
    ("src/engine/obj-promise.c", "sUnhandledTail"): "unhandled-rejection ledger list (append-only, creation order)",
    ("src/engine/obj-promise.c", "sCapInflight"): "the in-flight NewPromiseCapability singleton (reentrant executor law)",
    ("src/engine/obj-promise.c", "sPlainCtorKey"): "the plain-shape protector's resident 'constructor' key (first use, root-marked)",
    ("src/engine/obj-promise.c", "sPlainPromiseProto"): "the plain-shape protector's cached intrinsic Promise.prototype (first use, root-marked)",
    ("src/engine/obj-promise.c", "sPlainReady"): "the plain-shape protector's first-use gate (resident cache init)",

    # io — stdin (the process.stdin tier)
    ("src/io/stdin.c", "sStdin"): "the one process.stdin object (minted at boot, root-marked)",
    ("src/io/stdin.c", "sStarted"): "fd-0-in-the-poll-loop latch (lazy flow registration)",
    ("src/io/stdin.c", "sEof"): "sticky EOF latch (stdin is done after EOF, forever)",
    ("src/io/stdin.c", "sEncoding"): "setEncoding() selection (Buffer/utf8/latin1/hex/base64/utf16le)",
    ("src/io/stdin.c", "sTail"): "split multi-byte sequence stash across reads (utf8/utf16le)",
    ("src/io/stdin.c", "sTailLen"): "split sequence stash length",
    ("src/io/stdin.c", "sBytes"): "the C-consumer byte hooks (readline's line splitter)",
    ("src/io/stdin.c", "sEofFn"): "the C-consumer EOF hooks (readline's close path)",
    ("src/io/stdin.c", "sCtx"): "the C-consumer contexts (the interface objects; root-marked)",
    ("src/io/stdin.c", "sConsumerActive"): "consumer slot liveness flags",
    ("src/io/stdin.c", "sConsumerEofSent"): "consumer EOF-once latch (EOF fires once per slot)",
    ("src/io/stdin.c", "sRegBuf"): "regular-file stdin: whole-file bytes gathered at registration for the first-loop-turn replay (pipes/TTYs never touch it)",
    ("src/io/stdin.c", "sRegLen"): "regular-file stdin: the gathered byte count",

    # io — the loop's tables and the per-tier registries
    ("src/io/loop.c", "sLoopFd"): "the one kqueue/epoll fd",
    ("src/io/loop.c", "sIoHandler"): "the composition-root I/O consumer hook",
    ("src/io/loop.c", "sFdEvCap"): "capacity of the per-fd event table (grown to the highest registered fd on demand; never shrinks)",
    ("src/io/loop.c", "sFdEv"): "fd->event-kind table",
    ("src/engine/gc.c", "sSlabFreeCount"): "slabs currently retained in the reuse free list (capped at SLAB_CACHE_MAX; the rest are freed back to the allocator at sweep)",
    ("src/io/loop.c", "sIoCount"): "registered I/O interest count",
    ("src/io/loop.c", "sLastNohugeMs"): "rate-limit clock for the MADV_NOHUGEPAGE self-marking pass (15 s cadence; boot-monotonic)",
    ("src/io/loop.c", "sCTimers"): "the C-timer table (boot-time event timers, (due, seq) order)",
    ("src/io/loop.c", "sCSeq"): "tie-break sequence for the C-timer firing order",
    ("src/io/loop.c", "sCTimerCounter"): "C-timer id counter",
    ("src/io/dns.c", "sDnsPort"): "the resolver port (resolv.conf lane)",
    ("src/io/timer.c", "sTimerProto"): "Timeout face prototype",
    ("src/io/timer.c", "sTimers"): "the timer table",
    ("src/io/timer.c", "sSeq"): "tie-break sequence for (due, seq) firing order",
    ("src/io/timer.c", "sId"): "timer id counter",
    ("src/io/ws.c", "done"): "ws registry one-shot gate",
    ("src/io/ws.c", "sWs"): "the WebSocket connection table",
    ("src/io/ws.c", "sWsProto"): "WebSocket prototype",
    ("src/io/eventsource.c", "sSrcs"): "the EventSource connection table",
    ("src/io/eventsource.c", "sTickFn"): "the hidden tick native (set at boot)",
    ("src/io/net.c", "sConns"): "the connection table (MConn roots)",
    ("src/io/net.c", "sSpares"): "destroyed MConn structs recycled for conn_alloc — bounded (256) reuse pool; holds no live state, owns nothing (buffers are freed at teardown); a slot is either memset-zeroed on reuse or leaked-free on overflow",
    ("src/io/net.c", "sSparesN"): "the spares pool fill level — 0..256; pairs with sSpares; reset never happens (pool drains into conns), which is the intended recycling law",
    ("src/io/net.c", "sListenerCount"): "active listener count",
    ("src/io/net.c", "sListenerFds"): "listener fd table",
    ("src/io/net.c", "sListenerHttp"): "listener plaintext/http flag lane",
    ("src/io/net.c", "sListenerServer"): "listener server-value roots",
    ("src/io/net.c", "sReqProto"): "http IncomingMessage prototype",
    ("src/io/net.c", "sResProto"): "http ServerResponse prototype",
    ("src/io/net.c", "sSockProto"): "net Socket prototype",
    ("src/io/net.c", "sSrvProto"): "http Server prototype",
    ("src/io/net.c", "net_inited"): "net registry one-shot gate",
    ("src/io/net.c", "sKeyCache"): "connection header-key cache",
    ("src/io/net.c", "sKeyLit"): "header-key cache literals",
    ("src/io/net.c", "sKeyCount"): "header-key cache fill level",
    ("src/io/net.c", "sWire"): "wire-format scratch ring (response/TLS encoding)",
    ("src/io/net.c", "sWireRot"): "wire scratch ring cursor",
    ("src/io/net.c", "cached"): "MIKRO_MAX_REQUEST_BYTES / MIKRO_MAX_CONN read-once caches (boot-validated, never change)",
    ("src/io/net.c", "sMaxConn"): "the configured connection-table bound (MIKRO_MAX_CONN; the boot check exits loudly on invalid env)",
    ("src/io/net.c", "sDispatchGhosts"): "dispatch-lifetime GC roots — the response object of each in-flight HTTP dispatch, cleared at dispatch end; lets the jobs-drain GC see responses whose conn was torn down inside the handler (connection: close)",
    ("src/io/fetch.c", "fetch_inited"): "fetch registry one-shot gate",
    ("src/io/fetch.c", "sBodies"): "the streaming-body table (fd->body demux)",
    ("src/io/fetch.c", "sExchanges"): "the async fetch exchange table (per-in-flight state machine)",
    ("src/io/fetch.c", "sHeadersProto"): "Headers prototype",
    ("src/io/fetch.c", "sResponseProto"): "Response prototype",
    ("src/io/fetch.c", "sControllerProto"): "AbortController prototype",
    ("src/io/fetch.c", "sSignalProto"): "AbortSignal prototype",
    ("src/io/fetch.c", "sb"): "header scratch ring (4x512)",
    ("src/io/fetch.c", "sbRot"): "header scratch ring cursor",
    ("src/io/fetch.c", "sFetchQueue"): "the parked fetch overflow FIFO (the ≤64-deep deferred call ring; GC-rooted, drained by queue_promote/queue_sweep)",
    ("src/io/fetch.c", "gQueueCount"): "fill cursor of the parked fetch overflow FIFO",
    ("src/io/fetch.c", "gQueueSweepArmed"): "one-shot arm gate for the shared AbortError sweep ctimer (armed while >0 queued work can still abort)",

    # runtime
    ("src/runtime/events.c", "ee_methods_proto"): "EventEmitter prototype",
    ("src/host.c", "sScriptArgc"): "process.argv shape (main hands it over)",
    ("src/host.c", "sScriptArgv"): "process.argv shape (main hands it over)",
    ("src/host.c", "sSpawnSelfOutstanding"): "outstanding spawnSelf children (the GC roots walk for promise liveness)",
    ("src/host.c", "perf_origin_ms"): "monotonic origin planted by the process patch at boot (uptime/performance.now)",
    ("src/host.c", "sConsoleGroupDepth"): "console group indent depth (console.group family)",
    ("src/host.c", "sConsoleTrack"): "console.time/count label table (fixed-capacity, boot-zeroed)",
    ("src/host.c", "sConsoleTrackLen"): "console label table fill cursor",
    ("src/host.c", "buf"): "function-local scratch for the console label store (returned pointer consumed synchronously)",
    ("src/modules.c", "sArgScratch"): "argv scratch ring (fs promises lanes)",
    ("src/modules.c", "sArgRot"): "argv scratch ring cursor",
    ("src/modules.c", "sDirentProto"): "fs.Dirent prototype",
    ("src/modules.c", "sStatProto"): "fs.Stats prototype",
    ("src/modules.c", "sHandleProto"): "fs FileHandle prototype",
    ("src/modules.c", "sModuleNs"): "builtin module namespace cache (per-module once)",
    ("src/modules.c", "done"): "namespace mint one-shot gate",
    ("src/runtime/url.c", "proto"): "URL/URLSearchParams prototype singleton",
}


def strip_comments_strings(text):
    out = []
    i, n = 0, len(text)
    while i < n:
        two = text[i : i + 2]
        if two == "/*":
            j = text.find("*/", i + 2)
            j = n if j == -1 else j + 2
            # blank the comment but keep its newlines — line numbers
            # stay true (a solid space-run would merge lines)
            out.append("".join(c if c == "\n" else " " for c in text[i:j]))
            i = j
        elif two == "//":
            j = text.find("\n", i)
            j = n if j == -1 else j
            out.append(" " * (j - i))
            i = j
        elif text[i] in "\"'":
            q = text[i]
            out.append(q)
            i += 1
            while i < n and text[i] != q:
                if text[i] == "\\":
                    out.append("  ")
                    i += 2
                else:
                    out.append(" ")
                    i += 1
            out.append(q)
            i += 1
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


def has_store(line, name):
    """A store through name on this line (decl lines are pre-excluded):
    `name = x`, `name[i][j] = x`, `name++`, compound stores. Member
    fields (x->name, y.name) are not the static. Comparisons (==, !=,
    <=, >=) are not stores."""
    for m in re.finditer(r"\b%s\b" % re.escape(name), line):
        i = m.start()
        if i > 0 and line[i - 1] in ".>":
            continue  # struct member, not the static
        j = m.end()
        n = len(line)
        # consume chain of balanced bracket groups: name[a][b[c]]...
        while True:
            while j < n and line[j] in " \t":
                j += 1
            if j < n and line[j] == "[":
                depth = 0
                while j < n:
                    if line[j] == "[":
                        depth += 1
                    elif line[j] == "]":
                        depth -= 1
                        if depth == 0:
                            j += 1
                            break
                    j += 1
                continue
            break
        rest = line[j:].lstrip()
        if rest.startswith("++") or rest.startswith("--"):
            return True
        if rest.startswith("="):
            if not rest.startswith("=="):
                return True
        if re.match(r"^[-+*/%&|^]=", rest):
            return True
    return False


TYPE_WORDS = {"void", "char", "short", "int", "long", "float", "double",
              "signed", "unsigned", "const", "volatile", "struct", "enum",
              "union", "static", "extern", "register", "_Bool", "bool",
              "size_t", "ssize_t", "ptrdiff_t", "intptr_t", "uintptr_t",
              "uint8_t", "uint16_t", "uint32_t", "uint64_t",
              "int8_t", "int16_t", "int32_t", "int64_t"}


def head_names(buf):
    """The identifiers declared by the declarator part (after
    `static`). Handles multi-declarator lines and inline struct
    definitions; the declared name always precedes the first bracket."""
    head = buf.split("=", 1)[0]
    if "{" in head:  # inline struct/enum def: the name follows its braces
        head = head[head.rfind("}") + 1:]
    head = head.split(";", 1)[0]
    segs, d, cur = [], 0, ""
    for ch in head:
        if ch in "([":
            d += 1
        elif ch in ")]":
            d -= 1
        if ch == "," and d == 0:
            segs.append(cur)
            cur = ""
        else:
            cur += ch
    segs.append(cur)
    names = []
    for seg in segs:
        idents = re.findall(r"[A-Za-z_][A-Za-z0-9_]*", seg.split("[", 1)[0])
        if not idents:
            continue
        name = idents[-1]
        if name in TYPE_WORDS:
            continue
        names.append(name)
    return names


def decl_complete(buf):
    """A joined declaration is complete when its braces balance and a
    ';' or a literal initializer has been seen."""
    if buf.count("{") != buf.count("}"):
        return False
    return ";" in buf or bool(re.search(r'=\s*({|")', buf))


def harvest(path):
    """Yield (line, name, local, needs_census) for every static object
    decl. Multi-line declarations (inline struct defs, wide tables) are
    joined before extraction. Function-local statics never run the
    store scan: a seed rules them state, a literal table a table
    (same-named locals elsewhere would poison a file-wide scan).
    File-scope names are convention-unique, so theirs scans the file
    outside the declaration's own line span."""
    text = strip_comments_strings(path.read_text())
    lines = text.split("\n")  # NOT splitlines: U+0085/U+2028 in comments
    decls = []
    depth = 0
    in_pp = False  # inside a_multi-continuation #define body
    i, n = 0, len(lines)
    while i < n:
        raw = lines[i]
        stripped = raw.strip()
        if in_pp or stripped.startswith("#"):
            # macro bodies (static-looking fn templates with ## pastes
            # and their own braces) are not source — skip whole
            in_pp = raw.rstrip().endswith("\\")
            depth += raw.count("{") - raw.count("}")
            i += 1
            continue
        delta = raw.count("{") - raw.count("}")
        # widen the net past `static`: the engine strata share a handful
        # of boot-state globals across translation units (sSegOff,
        # sPlainProtos — extern via vm-internal.h). An extern global is
        # the same law-carrying object; classifying only `static`s
        # would let split state slip the census.
        is_static = stripped.startswith("static") and \
            not stripped.startswith("static inline")
        global_def = depth == 0 and not is_static and bool(re.match(
            r"^(?!typedef\b)(?!struct\b)(?!enum\b)(?!union\b)(?!extern\b)"
            r"[A-Za-z_][A-Za-z0-9_ \*]+\b[A-Za-z_][A-Za-z0-9_]*\s*(\(|\[|=|;)",
            stripped)) and "{" not in stripped
        if is_static or global_def:
            first = re.match(r"^(?:static\s+)?(.+?)$", stripped).group(1)
            # function pointer: static <ret> (*name)(args) [ = seed ] —
            # the arm itself (dispatch selector, hook): state, always
            fp = re.match(r"^[A-Za-z_][A-Za-z0-9_ \*]*\(\*\s*([A-Za-z_][A-Za-z0-9_]*)\)\s*\(", first)
            if fp:
                decls.append((i + 1, 1, fp.group(1), depth > 0, True))
                depth += delta
                i += 1
                continue

            # function definition/prototype: name( on the first line —
            # never join past it (the body's locals would be swallowed)
            if re.match(r"^[A-Za-z_][A-Za-z0-9_ \*]*?\b[A-Za-z_][A-Za-z0-9_]*\s*\(", first):
                depth += delta
                i += 1
                continue

            buf = first
            span = 1
            # join continuation lines until the declaration is complete
            # (the depth deltas of the span cancel: decl braces balance)
            while i + span < n and not decl_complete(buf):
                nxt = lines[i + span]
                delta += nxt.count("{") - nxt.count("}")
                buf += " " + nxt.strip()
                span += 1

            # literal initializer: a braced/string literal table, or a
            # const scalar (kFoo = 1527.0 — constant-shaped, never a seed)
            literal = bool(re.search(r'=\s*({|")', buf)) or \
                ("const" in buf.split("=", 1)[0] and
                 bool(re.search(r"=\s*[^=]", buf)))
            for name in head_names(buf):
                decls.append((i + 1, span, name, depth > 0, literal))
            depth += delta  # spans folded into delta above — advance by span
            i += span
            continue
        depth += delta  # non-static line: its own braces, one step
        i += 1
    results = []
    for ln, span, name, local, literal in decls:
        wrote = False
        if not local:
            wrote = any(has_store(l2, name)
                        for j, l2 in enumerate(lines, 1)
                        if not (ln <= j < ln + span))
        results.append((ln, name, local, (not literal) or wrote))
    return results


def main():
    missing, stale = [], []
    found = set()
    for path in sorted(SRC.rglob("*.c")):
        rel = path.relative_to(ROOT).as_posix()
        try:
            entries = harvest(path)
        except Exception as e:  # loud, never silent
            print(f"statics-census: DETECTOR FAILURE on {rel}: {e}")
            return 1
        for ln, name, local, needs in entries:
            if not needs:
                continue
            found.add((rel, name))
            if (rel, name) not in CENSUS:
                missing.append(f"{rel}:{ln}: '{name}' carries boot state — "
                               f"add it to CENSUS with a reason")
    for entry in CENSUS:
        if entry not in found:
            stale.append(entry)
    if missing or stale:
        for m in missing:
            print(f"statics-census: MISSING: {m}")
        for f, name in stale:
            print(f"statics-census: STALE: {f}: '{name}' — census entry "
                  f"nothing detects (stale; remove or fix the detector)")
        return 1
    print(f"statics-census: ok — {len(CENSUS)} state statics, every one carries a reason")
    return 0


if __name__ == "__main__":
    sys.exit(main())
