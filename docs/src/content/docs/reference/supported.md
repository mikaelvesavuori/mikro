---
title: What mikro supports
description: The plain-language surface table — what works, what differs, what is refused, what is absent.
---

Mikro is Node.js 26 minus a short, explicit exclusion list. Everything
not on the exclusion list is in, and CI verifies each row against
Node. This page is the readable version of that contract. The
exclusion list of record is [the README](https://github.com/mikaelvesavuori/mikro/blob/main/README.md#what-mikro-doesnt-run); every
divergence noted here has a failing-if-broken test and an entry
in [the deviations index](https://github.com/mikaelvesavuori/mikro/blob/main/docs/deviations.md).

Statuses used below:

- **Works** — behaves like Node 26, verified in CI.
- **Works, differs** — does the job; differs exactly as described (that's why the row says so) and the difference is test-pinned.
- **Refused** — fails with a specific error, usually at parse time. Never a silent misparse.
- **Absent** — the name does not exist. Touching it is an error.

The comparison target is Node 26 LTS.

## Language

| Feature | Status | Notes |
|---|---|---|
| Classes: fields, static blocks, private names, `extends`, `super` | Works | `class X extends Array` is refused at class definition; `@@species` still works on the shipped built-ins |
| `async`/`await`, top-level await | Works | Same tick order as Node, byte-verified |
| Generators, async generators, `for await` | Works | `yield*` in async generators is refused (out-of-profile, no bundle motion) |
| Destructuring (patterns, defaults, nesting, rest) | Works | Computed keys in patterns and member targets in assignment position are refused |
| Template literals, tagged templates | Works | |
| Optional chaining `?.`, nullish coalescing `??`, logical assignment | Works | |
| JSON: `parse`/`stringify`, `reviver` (3-arg), `toJSON`, `rawJSON`/`isRawJSON` | Works | |
| RegExp | Works, differs | Flags `g i m s y u`; lookahead; single-digit backrefs; Unicode property escapes (`\p{…}`) with `u`; full Unicode case mapping. Out: lookbehind, named groups, `v` and `d` flags, multi-digit backrefs. Errors are parse-time SyntaxErrors, never wrong matches |
| Iterator helpers, `Iterator.from`/`concat` | Works | ES2025/ES2026 |
| `Promise`: `withResolvers`, `try`, `all/race/any/allSettled` | Works | Combinators are iterable-driven like Node; ordering and tick timing match |
| ES2026 collection surface: Set methods, `getOrInsert`/`getOrInsertComputed`, `Object.groupBy`/`Map.groupBy`, `Array.fromAsync`, `Object.hasOwn` | Works | |
| Binary data: typed arrays (nine kinds), `ArrayBuffer`, `DataView`, base64/hex statics | Works, differs | No `BigInt64Array`/`BigUint64Array`, no `Float16Array`; no detach/resize; no resizeable buffers; views cap at a large internal ceiling |
| Symbols | Works | |
| `WeakRef`, `FinalizationRegistry` | Works, differs | Keys in `WeakMap`/`WeakSet` live while the container does (conservative liveness) |
| Dynamic `import` | Works, differs | Literal specifiers only — `import("node:fs")` and bare builtin aliases are in; computed or arbitrary specifiers are a SyntaxError at parse time |
| `eval`, `WebAssembly` | Absent | The names do not exist; no runtime code generation, ever |
| `new Function` | Refused | The name exists but is not a constructor — TypeError |
| `Proxy`, `Reflect` | Absent | |
| `BigInt` | Absent | |
| Sloppy mode, `with` | Refused | Every module runs in strict mode |
| Annex-B `__lookupGetter__` / `__lookupSetter__` | Absent | |

## The standard library

| Feature | Status | Notes |
|---|---|---|
| `console` + `util.format` | Works, differs | `log`/`info`/`warn`/`error`/`debug` (`debug` aliases `log`); single-line rendering; errors print without stack frames |
| `process`: `env`, `argv`, `exit`, `kill`, `pid`, `execPath`, `cwd` | Works, differs | `env` is a startup snapshot; `argv[1]` is the bundle path; `execPath` is the resolved own binary path; `cwd()` answers the process's working directory |
| `Buffer` | Works, differs | `allocUnsafe` returns zeroed memory; `fill` absent; distinct from typed arrays |
| `Date` | Works, differs | UTC-only; `Date.parse` accepts strict ISO; `getTimezoneOffset` answers 0 |
| `Math`, `Number` (incl. `toExponential`/`toPrecision`, full grammar) | Works | |
| `String`, full Unicode case mapping and trim set | Works | |
| `JSON`, `URL`/`URLSearchParams`, `TextEncoder`/`TextDecoder`, `AbortController`/`AbortSignal`, `structuredClone` | Works, differs | URL: WHATWG subset, no IDN/punycode. structuredClone refuses functions and symbols with the same `DataCloneError` Node throws |
| Timers (`setTimeout`…), `unref` | Works | |
| `fetch` | Works, differs | Blocking; `http://` only — `https://` rides the loopback forwarder map (`MIKRO_HTTPS_MAP`); ≤5 redirects |
| `AbortSignal` | Works, differs | No `.timeout` static |
| `EventSource` client | Works | SSE, exactly the spec |

## Builtin modules

| Module | Status | Notes |
|---|---|---|
| `node:fs` (+ `node:fs/promises`) | Works | Promises settle inline; create paths honor `{ mode }` from the options bag (octal number or octal string — writeFile/appendFile/open/mkdir, both faces); node's creation-only law: an existing file's mode is untouched |
| `node:path` | Works | |
| `node:http` server | Works | HTTP/1.1 + keep-alive; chunked responses; SSE byte-identical; inbound header names are lowercased at parse; body `data`/`end` events are delivered at listener-registration time |
| `node:net` | Works | Plaintext TCP client sockets |
| `node:crypto` | Works | `createHash("sha256")`, `createHmac`, `createCipheriv("aes-256-gcm")`, `scryptSync`, `randomBytes`, `timingSafeEqual` |
| `node:dns` | Works, differs | `dns.promises.resolveMx` only, blocking |
| `node:url`, `node:os`, `node:util`, `node:buffer`, `node:events`, `node:module` | Works | |
| `node:https`, `node:tls`, `node:http2`, `node:child_process` | Stub | Module loads; use throws (the error names the reason — TLS is your edge's job) |
| `node:stream`, `node:test`, `node:worker_threads`, and every other `node:*` not listed | Refused | Not a builtin module — parse-time SyntaxError naming the legal list. Stream-shaped needs are covered by chunked responses and streaming fetch bodies |

## The deliberate exclusions

The full reasoning and every refusal text live in
[the README](https://github.com/mikaelvesavuori/mikro/blob/main/README.md#what-mikro-doesnt-run).

| Excluded | Why |
|---|---|
| `eval`, `new Function`, WebAssembly | No runtime code generation, period — it keeps the binary auditable |
| `Proxy`, `Reflect`, `BigInt` | No observed usage; small, conservative runtime |
| `Intl`, `Temporal` | Locale tables too big; unused |
| `Atomics`, `SharedArrayBuffer` | One process, one thread; concurrency = processes |
| `npm` / CJS / `require` | Single-file bundles only; the bundle is the SBOM |
| TLS in the binary | Auditability; `MIKRO_HTTPS_MAP` maps `https://` to a loopback forwarder |
| Node streams | Chunked live responses and fetch streaming bodies instead |
| `class X extends Array` | Refused at class definition; `@@species` reads still work |
| RegExp lookbehind, named groups, `v`/`d` flags | Conservative engine — refused at parse time, never a wrong match |

## Limits

- Stack depth ~10k frames — a loud `RangeError`, not a misparse.
- Array element ceilings and a bounded local-count/profile; an internal step bound on execution.
- Request headers ≤16 KB, bodies ≤4 MB.
- Typed-array views cap at a large internal ceiling.
- No resizeable `ArrayBuffer`.

## Something missing from this page?

If a name is not listed here and not excluded above, it works — and if
it doesn't, that's a bug we want to hear about. The full contract —
every exclusion, with reasons and exact refusal texts — is
[the README](https://github.com/mikaelvesavuori/mikro/blob/main/README.md#what-mikro-doesnt-run); the index of intentional
differences mapped to source and pins is
[deviations.md](https://github.com/mikaelvesavuori/mikro/blob/main/docs/deviations.md).
