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
| Numbers | Works | Decimal, `0x`/`0o`/`0b` (both cases), `_` separators between digits (node's NumericSeparator law); legacy `0N` octal and BigInt literals refused; bare `.5` fractions legal |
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
| `console` + `util.format` | Works, differs | `log`/`info`/`warn`/`error`/`debug` (`debug` aliases `log`); single-line rendering; errors print without stack frames. `assert`, `time`/`timeLog`/`timeEnd`, `count`/`countReset`, `table` (borderless aligned columns, not node's box grid), `group`/`groupCollapsed`/`groupEnd` (2-space indent), `trace` (no frame lines), `clear` (TTY only), `dir` |
| `process`: `env`, `argv`, `exit`, `kill`, `pid`, `ppid`, `argv0`, `execPath`, `cwd`, `chdir`, `umask`, `platform`, `arch`, `version`, `versions`, `uptime`, `hrtime`, `exitCode`, `memoryUsage` | Works, differs | `env` is a startup snapshot; `argv[1]` is the bundle path; `execPath` is the resolved own binary path; `exitCode` sets the script-end status; `hrtime` returns `[s, ns]` (no `.bigint` — no BigInt); `versions` is `{ mikro: … }` only |
| `Buffer` | Works, differs | `alloc`, `allocUnsafe` (returns zeroed memory), `from` (string/Buffer/array/TypedArray/ArrayBuffer — the `(byteOffset, length)` ArrayBuffer form is a loud refusal), `byteLength`, `concat`, `isBuffer`, `equals` (Buffer or Uint8Array); `fill` absent; distinct from typed arrays |
| `Date` | Works, differs | UTC-only; `Date.parse` accepts strict ISO; `getTimezoneOffset` answers 0 |
| `Math`, `Number` (incl. `toExponential`/`toPrecision`, full grammar) | Works | |
| `String`, full Unicode case mapping and trim set | Works, differs | `localeCompare` compares by UTF-16 code units, case-sensitive, locale-independent (the engine's canonical string order, the same order mikro's default `sort` uses); the `locales`/`options` arguments are accepted and ignored; canonically-equivalent but code-unit-different strings compare unequal. `normalize`/`isWellFormed` are absent — the names do not exist |
| `JSON`, `URL`/`URLSearchParams`, `TextEncoder`/`TextDecoder`, `structuredClone` | Works, differs | URL: WHATWG subset, node-true on the wire-relevant laws (TAB/LF/CR stripped, path/query/frag/userinfo percent-encoded, `%2e` dot segments, host C0 refusal, port ≤ 65535, userinfo preserved in href); still no IDN/punycode, no port default elision, and `.hash` is a plain own prop that does not refresh href; structuredClone refuses functions/symbols with the same `DataCloneError` |
| `AbortController`/`AbortSignal` | Works, differs | `AbortSignal` is a real global; controller signals are instances; `AbortSignal.abort()` and `AbortSignal.timeout(ms)` present (timeout flips the signal and fails any in-flight or queue-parked fetch bound to it, with `AbortError`); no `.any`, no events, reason not modeled; `new AbortSignal()` throws the same `TypeError` Node throws |
| `performance` (perf_hooks global) | Works, differs | `performance.now()` (ms, monotonic, since process boot) and `performance.timeOrigin` (epoch ms); no marks/measures yet |
| Timers (`setTimeout`…), `unref` | Works | |
| `fetch` | Works, differs | Loop-integrated (settle at head); `http://` only — `https://` rides the loopback forwarder map (`MIKRO_HTTPS_MAP`); ≤16 concurrent exchanges — overflow parks in a bounded 64-entry FIFO queue, so `Promise.all` fan-outs work and fail loudly only past the bound; an overall 30 s deadline counts from the call; `AbortSignal` works while parked; completed bodies move to a GC-managed stash, so unconsumed bodies pin no slot; the body faces always settle real promises; `arrayBuffer()` resolves to a mikro `Buffer` (its own kind), not a real `ArrayBuffer`; ≤5 redirects |
| `EventSource` client | Works | SSE, exactly the spec — including `retry: 0`, which mikro honors as an immediate reconnect (as node does, clamped at 2^31−1) rather than forcing a floor |

## Builtin modules

| Module | Status | Notes |
|---|---|---|
| `node:fs` (+ `node:fs/promises`) | Works | Promises settle inline; create paths honor `{ mode }` (octal number or octal string); node's creation-only law. `fs.constants` (F_*/O_* from the platform `fcntl.h`). fd-level face: `openSync`/`readSync`/`writeSync`/`closeSync`/`fstatSync`, `realpathSync`/`lstatSync`/`mkdtempSync`/`symlinkSync`/`readlinkSync`, plus fs/promises twins. open flags are the Mikro subset (`r`, `r+`, `w`, `wx`, or a number); anything else is a loud refusal, not a silent accept. fd-level errors carry node-style `.code` (`EBADF`, `ENOENT`, …) |
| `node:path` | Works | |
| `node:http` server | Works | HTTP/1.1 + keep-alive; chunked responses; SSE byte-identical; inbound header names are lowercased at parse; body `data`/`end` events are delivered at listener-registration time. `STATUS_CODES` and `METHODS` are present |
| `node:net` | Works | Plaintext TCP client sockets; `isIP`/`isIPv4`/`isIPv6` |
| `node:crypto` | Works | `createHash("sha256")`, `createHmac`, `createCipheriv("aes-256-gcm")` (incl. `setAAD`), `scryptSync`, `randomBytes`, `timingSafeEqual` |
| `node:dns` | Works, differs | `dns.promises.resolveMx` only, blocking; answers must match the query (qid, question, source resolver — spoofed datagrams are discarded); non-ASCII hostnames are refused loudly |
| `node:url`, `node:os`, `node:util`, `node:buffer`, `node:events`, `node:module` | Works | `node:os`: loadavg, uptime, platform, arch, totalmem, freemem, hostname, tmpdir, homedir, cpus, networkInterfaces, availableParallelism, endianness, type, release, version, machine, userInfo + `EOL`, `devNull`. `node:events`: `events.once()` is present |
| `node:https`, `node:tls`, `node:http2`, `node:child_process` | Stub | Module loads; use throws (the error names the reason — TLS is your edge's job) |
| `node:stream`, `node:test`, `node:worker_threads`, and every other `node:*` not listed | Refused | Not a builtin module — parse-time SyntaxError naming the legal list. Stream-shaped needs are covered by chunked responses and streaming fetch bodies |

## The deliberate exclusions

The full reasoning and every refusal text live in
[the README](https://github.com/mikaelvesavuori/mikro/blob/main/README.md#what-mikro-doesnt-run).

| Excluded | Why |
|---|---|
| `eval`, `new Function`, WebAssembly | No runtime code generation, period — it keeps the binary auditable |
| `Proxy`, `Reflect`, `BigInt` | No observed usage; small, conservative runtime |
| `Intl`, `Temporal`, `String.prototype.normalize`, `String.prototype.isWellFormed` | No Unicode normalization tables; the names do not exist. `localeCompare` exists but compares by UTF-16 code units, locale-independent |
| `Atomics`, `SharedArrayBuffer` | One process, one thread; concurrency = processes |
| `npm` / CJS / `require` | Single-file bundles only; the bundle is the SBOM |
| TLS in the binary | Auditability; `MIKRO_HTTPS_MAP` maps `https://` to a loopback forwarder |
| Node streams | Chunked live responses and fetch streaming bodies instead |
| `class X extends Array` | Refused at class definition; `@@species` reads still work |
| RegExp lookbehind, named groups, `v`/`d` flags | Conservative engine — refused at parse time, never a wrong match |

## Limits

- Stack depth ~10k frames — a loud fatal `mikro: call stack overflow: too deep (profile bound)` and exit 1, not a catchable `RangeError` and not a misparse. (The docs previously claimed a `RangeError` here — that was wrong; the error is a process exit.)
- Native recursion is budgeted too — running out is a catchable throw, not a crash: `JSON.parse`/`JSON.stringify`/`structuredClone`/`Array.prototype.flat(Infinity)` throw `RangeError: Maximum call stack size exceeded` past ~4,096 nesting levels; regex exec with heavily-nested stateful repeats throws `RangeError: pattern too complex (profile bound)` past 1,024 recursion levels; the compiler refuses expressions nested past 512 levels and statements past 1024 with an exact-line `SyntaxError` (also via `mikro --check`).
- Array element ceilings and a bounded local-count/profile; an internal step bound on execution. `new Array(n)` refuses n > 100,000,000 (`RangeError`).
- Request headers ≤16 KB, bodies ≤4 MB.
- fetch: 16 in-flight exchanges + 64 parked (FIFO); 32 concurrent streaming bodies (completed bodies stash JS-side); 30 s overall deadline per call, parking included.
- Typed-array views cap at a large internal ceiling.
- No resizeable `ArrayBuffer`.

## Something missing from this page?

If a name is not listed here and not excluded above, it works — and if
it doesn't, that's a bug we want to hear about. The full contract —
every exclusion, with reasons and exact refusal texts — is
[the README](https://github.com/mikaelvesavuori/mikro/blob/main/README.md#what-mikro-doesnt-run); the index of intentional
differences mapped to source and pins is
[deviations.md](https://github.com/mikaelvesavuori/mikro/blob/main/docs/deviations.md).
