# Mikro

![Mikro](docs/src/assets/logo.svg)

**A tiny, zero-dependency JavaScript runtime that runs your Node bundle as a single ~1.5 MB binary.**

[![CI](https://github.com/mikaelvesavuori/mikro/actions/workflows/ci.yml/badge.svg)](https://github.com/mikaelvesavuori/mikro/actions/workflows/ci.yml)

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](https://opensource.org/licenses/MIT)

---

- **Runs your Node bundle as-is** — a single-file ESM bundle (`esbuild --bundle --format=esm --platform=node --target=node24`), no resolver, no `node_modules`, no network access at build time
- **Node-shaped builtins** — fs (+promises), http server (chunked live responses, SSE), fetch (streaming bodies), crypto (HMAC, aes-256-gcm, sha256, scrypt, random), Buffer, URL, dns, events, plaintext TCP client sockets, timers with the two-lane nextTick ordering, process, JSON, console; the full surface is in [docs/modules.md](docs/modules.md)
- **Byte-for-byte stdout parity with Node 26** — CI diffs the 105-file corpus and the package census with zero tolerance, runs the 1000-seed fuzzer, and keeps the binary ASan-clean; the in-slice test262 windows run with zero unexplained failures
- **Tiny footprint** — ~1.5 MB static binary (~650 KB gzipped), ~10 ms cold start, ~4.1 MB resident while idling, a 43-syscall census
- **No runtime code generation** — no eval, no `new Function`, no vm, no WebAssembly; anything outside the profile fails with a specific error at the exact line
- **An explicit, enforced exclusion list** — `mikro --check` at build time and the VM at runtime enforce the same list; everything not on it is in
- **One binary** — fully static on Linux (musl x86_64 and aarch64, verified; nothing is loaded after exec); native arm64 on macOS, where Apple allows no full-static — libSystem is the one dylib
- **Honest benchmarks** — the losses ship next to the wins, and this file tells you when to use Node instead

**The pitch:** most deployed JavaScript is already a bundle — one file, static imports, a handful of Node builtins, the resolver's work already done at build time. Mikro runs exactly that and refuses everything else on purpose. The floor — no JIT, no threads, no locale tables, no TLS, no eval — is what buys the numbers: ~10 ms from exec to first record where Node 26 needs ~44 ms, ~4.1 MB resident where Node idles at ~51 MB, one ~1.5 MB static binary where Node 26 ships ~140 MB. The bill is the interpreter: CPU-bound JS runs 1.2x–83x slower than V8, and no JIT will ever close that gap. Every claim below is derived from the repo or reproduced by a make target — [prove it yourself](#prove-it-yourself).

## Quick start

```sh
make                      # dev build (cc; kqueue path on macOS, epoll on Linux)
./build/mikro bundle.mjs  # run a bundle
./build/mikro --check bundle.mjs             # parse-only profile check
./build/mikro examples/todo-notes/todo-notes.mjs  # the live demo — hosted tour: https://mikrosuite.com/mikro/docs/getting-started/tour/
```

Produce the bundle with esbuild (`--bundle --format=esm --platform=node --target=node24`) and run the output; that is the entire deployment model.

## What Mikro runs

**The language** is a frozen ES2026 profile, enforced in two places: `mikro --check` at build time and the VM itself at runtime. Both fail with a clear error at the exact line. In practice the profile covers full async/await, generators and async generators (including `for await`), classes with static blocks and private names, the iterator protocol, and the ES2023–ES2026 surface real bundles use: `Object.groupBy`, `Promise.withResolvers`, iterator helpers, the Set methods, `Array.fromAsync`, `Array.prototype.at`, the ES2026 typed-array base64/hex API. All of it byte-verified against Node.

**The builtins** mirror Node's shapes on purpose — see the bullet list above for the headline modules and [docs/modules.md](docs/modules.md) for every one of them. `Date` is the one builtin with a visibly narrower shape: UTC-only — `Date.parse` takes strict ISO, `getTimezoneOffset` answers 0 — mapped with every other intentional difference in [docs/deviations.md](docs/deviations.md).

## What Mikro doesn't run

Mikro is Node.js 26 with a short, explicitly enumerated exclusion list. Everything not on the list is in, and CI checks the parity row by row: byte-for-byte stdout against Node 26 across the corpus and the package census, plus the in-slice test262 windows with zero unexplained failures. The complete list:

<!-- profile-exclusions:start -->

Language:

- the eval family — `eval`, `new Function`, WebAssembly
- computed or non-literal dynamic `import`
- `Proxy`, `Reflect`
- `BigInt`
- sloppy mode, `with`
- `__lookupGetter__` / `__lookupSetter__` (Annex B)
- `class X extends Array` at class definition — species machinery on the shipped carriers is carried
- RegExp: lookbehind, named groups and `\k`, the `v` and `d` flags, multi-digit backrefs
- proper tail calls
- the `%Function%` family (`Function` constructor)

Ecosystems:

- `Intl`, `Temporal`
- `Atomics`, `SharedArrayBuffer`, `ShadowRealm`, `DisposableStack`
- `node:test`, `node:worker_threads`, the node streams API
- npm / CJS resolution (`require`, `createRequire`)

Runtime:

- TLS built into the binary — `https://` rides `MIKRO_HTTPS_MAP`
<!-- profile-exclusions:end -->

Why those are out:

| On the list | Why |
|---|---|
| `eval`, `new Function`, WebAssembly | no runtime code generation, period — it keeps the binary auditable |
| computed `import` | bundler model — every import resolves statically to the bundle or the builtins registry |
| `Proxy`, `Reflect`, `BigInt`, Annex B lookups | no observed usage in real bundles; a conservative runtime skips them |
| sloppy mode, `with`, the `%Function%` family | every module runs in strict mode; the Function constructor is eval with different syntax |
| `class X extends Array` | refused at class definition; the `@@species` protocol still works on the shipped built-in carriers |
| RegExp lookbehind, named groups, `v`/`d` flags, multi-digit backrefs | conservative engine — refused at parse time, never a wrong match |
| `Intl`, `Temporal` | locale tables are too big to carry; full Unicode case mapping still ships |
| `Atomics`, `SharedArrayBuffer`, worker threads | single-threaded by design; concurrency is processes |
| the node streams API, `node:test` | chunked live responses and streaming fetch bodies cover what bundled code actually does |
| npm / CJS resolution | the bundle is the dependency list — bundles, not resolvers |
| TLS in the binary | out permanently — `https://` rides `MIKRO_HTTPS_MAP` (a loopback TLS forwarder) |

That floor — no JIT, no threads, no locale tables, no TLS, no eval — is what keeps the binary at ~1.5 MB static (~650 KB gzipped) with a 43-syscall census. The usual refusals are plain errors: `new Function` → TypeError (`is not a constructor`); a computed `import` → SyntaxError naming the refusal; `require` is simply absent; node streams → SyntaxError listing the legal alternatives. If something is on the list, mikro stops at the exact line and tells you.

Mikro's reference is Node's actual behavior — parity means byte-for-byte stdout diffs against Node 26, and test262 runs in-slice as an independent second check. See [docs/deviations.md](docs/deviations.md) for every intentional difference, mapped to source and test pins, and [docs/testing.md](docs/testing.md#what-conformant-means-here) for the method.

## Build & run

```sh
make              # dev build (cc; kqueue path on macOS, epoll on Linux)
make dev          # the per-edit loop: --check + corpus byte-diff + live node oracle (seconds)
make test         # the corpus battery + 28 gates (node twins + the sidecar lane + live io + the example)
make verify       # the ship lane: trust + claims-check + vendor-check + t262 + asan + coverage + t262-sync
make check        # profile-check a file (parse-only)
make canary       # the full battery: cold-start, RSS, twins, t262 slice
make static       # Linux/Alpine static musl build (musl-gcc)
make static-arm64 # aarch64-linux-musl cross-build (zig cc)
```

## Prove it yourself

| Claim | Check |
|---|---|
| 12 packages + 2 ecosystem libraries byte-identical to Node 26 | `make test` — zero-tolerance diffs |
| 103 corpus transcripts are node-generated and byte-pinned (105-file check corpus) | `ls test/*.expected` |
| the fuzzer finds no divergence (CI: 1000-seed gate) | `make trust` |
| no memory-safety UB | the ASan battery in CI (`make asan`) |
| 43 syscalls, no dynamic code loading | the syscall census in CI |
| trivial cold start and RSS budgets | `make canary` |
| every divergence documented | this file + [docs/deviations.md](docs/deviations.md) |
| zero unexplained test262 failures | `make t262` |

Where the proof lives:

```text
test/*.expected   103 byte-pinned node-generated transcripts (the 105-file corpus check-pins all 105;
                  `hello.js` and `sha-vectors.js` are check-only), byte-diffed in CI
test/*-gate/      28 gates: node-twin proofs — esbuild bundles byte-diffed, the sidecar lane, the
                  live-io substrate, the live-response stream, streaming fetch bodies, the
                  EventSource SSE client, the WebSocket server upgrade, and the package faces
examples/todo-notes/  the todo-notes demo (live HTTP + durable state; `make examples-gate`)
test/vendor/      the vendored bundles + the census README
docs/testing.md   the two lanes and the conformance method
docs/deviations.md  the standing divergences, mapped to source and pins
docs/src/content/docs/ the tour, the benchmark tables, the plain-language feature pages (a Starlight site —
                  `npm run docs:build` — hosted at mikrosuite.com/mikro/docs)
```

One library in the census could not run: ajv 6 compiles validators with runtime `new Function`, which mikro refuses — TypeError, out by design. yaml 2's original blocker (the unicode-mode regex tier) has shipped, but yaml has not been re-run end-to-end, so mikro makes no claim about it. chalk 4 needs CJS `require`, which is out permanently.

Mikro's package gates are boot canaries: the real bundle starts and answers, or dies with the same bytes node produces. They are not package validation. Deep critical-path conformance belongs to the package itself — pikodb ships `npm run test:mikro` (writeMany/group-commit, CAS, ttl sweeps, `for await` table iteration, dictionary compression, corruption quarantine, and a cross-process cold load) and mikroconf ships one too (the defaults←file←config←CLI precedence chain, the parser/validator batteries, the `ValidationError` shape, and seed/corrupt cold-load phases), diffed node vs mikro. The rest of the census follows the same split.

## Benchmarks

Measured 2026-12-16 on macOS, node v26.15.0, medians. Hand-maintained, not CI-regenerated — reproduce with `make canary` and `make piko-bench`; the full tables, including where mikro loses, live in [docs/src/content/docs/reference/benchmarks.md](docs/src/content/docs/reference/benchmarks.md).

| | mikro | node 26 |
|---|---|---|
| Cold start, boot to first record | ~10 ms | ~44 ms (**~4.4x faster**) |
| Resident memory, idling | ~4.1 MB | ~51 MB |
| Download size | 526 KiB gzipped | 55.7 MB (v26.15.0 tarball) |
| On disk | 1265 KiB — one file | ~211 MB, 5,829 files |
| CPU-bound JS (JSON, regexes) | ~1.2x–83x slower (bytecode interpreter, no JIT) | — |
| fs-bound work (writes, reopen cycles) | at par to ~1.6x slower | — |
| HTTP server (`wrk`, on healthy CI runners) | 1.7x–2.4x throughput | baseline swings 2x+ |

Mikro wins on startup and footprint, pays the interpreter tax on CPU-bound code, and runs fs-bound work at or near par. If your workload needs raw request throughput or heavy JS compute, use Node.

## What Mikro is not

- **Not a JIT, and never will be.** CPU-bound JS (JSON parsing, regex-heavy work) runs through a bytecode interpreter at 1.2x–83x of V8's cost. If that is your workload, use Node.
- **Not the full Node API.** The builtins cover what bundled server code actually uses, and the exclusion list above is the contract — not a bug list.
- **Not package validation.** The package gates prove a bundle boots and answers; deep conformance belongs to each package's own test lane (see above).
- **Not audited yet.** A single static binary with no eval and no resolver is a good posture, not an audit. See Security.

## Security

mikro is a single static binary: no eval, no resolver, no dynamic loading, and every divergence is named in [docs/deviations.md](docs/deviations.md). It has not been independently audited, and it is **not suitable for production secrets, regulated data, or hostile multitenancy** until 1.0 or a commissioned audit.

*Safer* than Node, yes: fail-closed by removal — an injected string is never code, a refusal is an error at the exact line, never a silent approximation. *More secure*, no: TLS moved to the `MIKRO_HTTPS_MAP` sidecar, not away; the bundle's npm content is frozen at build time, not vetted; and the surface that remains is small but unweathered. A smaller attack surface is a posture, not an audit — [SECURITY.md](SECURITY.md) has the split, the posture, and how to report a vulnerability.

## License

MIT — see [LICENSE](LICENSE).
