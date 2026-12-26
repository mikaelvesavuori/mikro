# The modules map — one line each

Each line names the module's job and its one characteristic to remember.
[README.md](../README.md#what-mikro-doesnt-run) owns the what (the exclusions and
refusal texts); this map owns the where. When this map and the code
disagree, fix the map in the same commit.

The source tree is tiered — the filesystem IS the law: `src/leaf/`
(the plateau headers every tier may include), `src/engine/`
(the interpreter core), `src/runtime/` (the host surface), `src/io/`
(the event loop and network), `src/crypto/`. The composition roots —
`host.c`/`modules.c`/`main.c` — live at the `src/` top, where they
belong: they wire the tiers together. Engine includes nothing
above it; runtime composes engine; io composes engine+runtime+crypto;
crypto depends on nothing.
The direction is derived from the directories and enforced by
`tools/include-lint.py` and the allowlist
is empty — every cross-tier edge must be justified individually, forever.

Engine-private headers come in two classes: public engine faces (`vm.h`,
`object.h`, `lex.h`, …) any tier may include, and the private
implementation surface (`object-internal.h`, `vm-internal.h`,
`compile-internal.h` — named by the `-internal.h` suffix) the engine
tier alone may name. The leaf plateau lives in `src/leaf/`.
Includes stay flat
(everything is on the `-I` path: `-Isrc -Isrc/leaf -Isrc/engine
-Isrc/runtime -Isrc/io -Isrc/crypto`); the module paths below carry their tier prefix.

| module | the job |
|---|---|
| `main.c` | CLI entry: flag parsing (`--check`, `--version`), the profile-check pass, transcript drivers — pure wiring; the bytecode disassembler lives in `src/engine/dump.c` |
| `src/engine/dump.c` | the `--dump` bytecode disassembler: the opcode name table and the enum both expand `MIKRO_OPS` (`compile.h`) — names can never drift to `?` |
| `src/engine/lex.c` | the lexer: comments, strings/escapes, `$`-identifiers, control-paren regex-vs-division disambiguation |
| `src/engine/compile.c` + `compile.h` | the parser → bytecode front end: emission, the compile-end peephole fusion, upvalue-capture planning, `--check`-time loud rejects; `compile.h` carries the opcode set — the classes/scan/pattern strata live in `compile-class.c` / `compile-scan.c` / `compile-pattern.c`, sharing `compile-internal.h` (engine-private) |
| `src/engine/compile-class.c` | the classes tier: fields, preludes, the constructor synthesis (base + derived), static-element interleave, accessors, computed member names, `parse_class` |
| `src/engine/compile-scan.c` | the declaration-prescan machinery: the RegionScan hoist/let/import prescan, `scan_region`, `scan_pattern`, `enter_region`, `register_fndef`, `compile_hoisted_function` |
| `src/engine/compile-pattern.c` | the destructuring-pattern tier: `parse_pattern_build` + the PNode tree, the emitter, the assignment-position cover grammar, `hidden_name` |
| `src/engine/vm.c` | the interpreter core: the dispatch loop, frames, the absorbing-call machinery, the exception longjmp chain, the singleton state and its readers (the suspension/generator machinery lives in `vm-async.c`, the property tier in `vm-props.c`, boot in `vm-boot.c`) |
| `src/engine/vm-boot.c` | the boot stratum: `init_runtime` — the registry/intrinsic wiring (segments, segment minting order, prototypes, statics plants, symbol/iterator/typed-array faces) + the merged native-registry lane (`native_entry_fn`/`native_entry_name`, `m_native_fn_at_impl`) |
| `src/engine/vm-props.c` | the property tier: the receiver-decorated set/get family (`get_prop_recv`, `set_prop_recv`, symbol/index/super/fn-receiver arms) — the flat-object law's execution side |
| `src/engine/vm-async.c` | the suspension/generator/async-drive machinery: the MSuspend/MGenerator capture & resume, the async-generator drive, `gen_resume`/`gen_drive_impl`, the `m_gen_*` faces the natives call |
| `src/engine/object.c` | the value manifold's core: wrappers, containers core, symbols, the regex subject wrapper, the Object constructor/statics, the integrity + descriptor tiers, defineProperty, the toJSON consult, the intrinsic iterators, the GC-integration roots |
| `src/engine/obj-structured-clone.c` | DOMException + structuredClone + the WHATWG text codecs + btoa/atob |
| `src/engine/obj-date.c` | the Date tier: instances, UTC-family getters, statics, the RFC2822/ISO parser, the renderer |
| `src/engine/obj-regexp.c` | the RegExp tier: the RegExpExec helpers, @@split/replace/match/search arms, the constructor, methods, Get-protocols |
| `src/engine/obj-string.c` | the String tier: natives, full case conversion (UCD 17.0.0), String.raw, the kStringNatives/kStringStatics registries |
| `src/engine/obj-array.c` | the array tier: the array-like layer, natives, the ES2023 copy family, species helpers, the Array registries |
| `src/engine/obj-buffer.c` | the Buffer + typed-array tier: ArrayBuffer, typed arrays, the ES2026 Uint8Array base64/hex tier, the iterator-helper bridge, the kIterBuiltinNatives/kTypedArraySharedNatives + %TypedArray% intrinsic registries |
| `src/engine/obj-promise.c` | the promise tier: Promises, the microtask queue, unhandled-rejection tracking, the per-tick unhandled law, the capability tiers, NewPromiseCapability, the combinator bootstrap |
| `src/engine/obj-mapset.c` | the container tier: Map/Set instances + natives, the ES2025 Set methods, WeakMap/WeakSet, the WeakRef tier faces |
| `src/host.c` (root) | the globals and registry segments: console/math/json/URL statics, the global installation pass, `m_registry_table`'s switch, `process.spawnSelf` (the MIKRO_ALLOW_REEXEC re-exec primitive), `process.execPath` (the resolved own binary, via `host_self_path` in the leaf plateau) |
| `src/engine/value.c` + `value.h` | the tagged-value core: encoding, predicates, ToNumber/ToString, arithmetic helpers, `m_number_ascii` (the one number-formatting core) |
| `src/engine/gc.c` + `gc.h` | exact-roots mark-sweep at safe points; tracers, finalizers, the never-mid-callback rule |
| `src/io/loop.c` | the run-to-completion loop: poll → io → timers → microtask drain, quiescence exit |
| `src/io/stdin.c` | `process.stdin` — the fd-0 read path: lazy loop registration (pipes/TTYs ride poll; regular files read whole and replay at the first loop turn), `data`/`end`/`close`, the C-consumer table the readline interface hooks |
| `src/io/readline.c` | `node:readline` + `node:readline/promises` — the line-mode slice: `createInterface`, `question`/`prompt`/`setPrompt`/`getPrompt`/`close`, the async iterator, line split on `\n`/`\r`/`\r\n` |
| `src/io/timer.c` | `setTimeout`/`clearTimeout`/`setInterval`/`setImmediate`, (due, seq) firing |
| `src/io/net.c` | the HTTP server tier + raw sockets + the per-connection cache; buffers responses, registration-time body-event delivery |
| `src/io/fetch.c` | the loop-integrated HTTP client: async exchanges (16 in flight), a bounded 64-entry FIFO queue so `Promise.all` fan-outs park instead of spuriously rejecting, streaming bodies with a JS-side stash for unconsumed responses, redirects, abort, ceilings |
| `src/io/dns.c` | the blocking `resolveMx` slice: resolv.conf resolvers, UDP query, `.code` rejections |
| `src/runtime/url.c` | URL + URLSearchParams (pragmatic WHATWG subset) + file path conversions |
| `src/engine/regex.c` | the byte-indexed engine: the conservative literal subset, the `i` fold windows, UTF-16↔unit offset maps |
| `src/crypto/hash.c` | sha256: the portable FIPS core + runtime-dispatched arm64 crypto path; the x86 SHA-NI path is deliberately not compiled |
| `src/runtime/codec.c` | base64/base64url/hex encode/decode — the Buffer-encoding family |
| `src/crypto/aes.c` | aes-256-gcm only: GF(2^8) tables, cipher/decipher, auth-tag discipline |
| `src/crypto/scrypt.c` | RFC 7914 `scryptSync` |
| `src/runtime/cbrt.c` | V8-derived `Math.cbrt` (libm-parity for `m_number_ascii`) |
| `src/runtime/events.c` | the EventEmitter slice; fires listeners synchronously, registration order |
| `src/modules.c` (root) | `node:*` builtin namespaces: fs/path/crypto/os surfaces, fs/promises inline settles (FileHandle: `write`/`writeFile`/`sync`/`close`/`read`/`stat`), the literal-import arm |

Shared headers. The leaf plateau (`src/leaf/`, includable by every
tier): `common.h` (the small stuff), `value.h` and `gc.h` (the value
model and the GC face), `host.h` (registry + globals interface),
`codec.h` (the buffer-encoding face). Public engine face: `vm.h`
(the VM's public surface), `object.h` (the object model).
Private to the engine (the `-internal.h` suffix): `object-internal.h`
(non-static helpers shared between the object strata),
`vm-internal.h` (Frame/VM/MHandler/
MCheckpoint/MSuspend/MGenerator — shared between the vm strata: vm.c,
vm-async.c, vm-props.c and vm-boot.c)
and `compile-internal.h` (Binding/Compiler/PNode/RegionScan/MLexMode —
the compiler implementation types shared by the four compiler TUs).
Per-tier headers (`fetch.h`, `dns.h`, …) each carry a binding contract
comment.
