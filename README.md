# Mikro

![Mikro](docs/src/assets/logo.svg)

**A tiny, zero-dependency JavaScript runtime that runs your Node bundle as a single ~1.5 MB binary.**

[![CI](https://github.com/mikaelvesavuori/mikro/actions/workflows/ci.yml/badge.svg)](https://github.com/mikaelvesavuori/mikro/actions/workflows/ci.yml)

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](https://opensource.org/licenses/MIT)

---

- **Tiny footprint** — ~1.5 MB static binary (~650 KB gzipped), ~10 ms cold start, ~4.1 MB resident at idle, a 64-syscall census.
- **One binary** — fully static on Linux (musl x86_64 and aarch64; nothing is loaded after exec). Native arm64 on macOS, where Apple allows no full static; libSystem is the one dylib.
- **Runs a single esbuild bundle** — `esbuild --bundle --format=esm --platform=node --target=node24`. No resolver, no `node_modules`, no network access at build time.
- **Node-shaped builtins** — fs (plus promises), http server, fetch, crypto (HMAC, aes-256-gcm, sha256, scrypt, random), Buffer, URL, dns, events, TCP client sockets, timers, process (now with `stdin`), node:readline (line mode), console. Every module is listed on [docs/modules.md](docs/modules.md).
- **Byte-for-byte stdout parity with Node 26** — CI diffs the 116-file corpus and the package census with zero tolerance, runs the 1000-seed fuzzer, and keeps the binary ASan-clean. All 36,074 vendored test262 tests run in-slice with zero unexplained failures.
- **No runtime code generation** — no eval, no `new Function`, no WebAssembly. Anything outside the profile fails with a specific error at the exact line.
- **One exclusion list, enforced twice** — `mikro --check` at build time and the VM at runtime enforce the same list. Everything not on the list is in.

Most deployed JavaScript is already a bundle: one file, static imports, a handful of Node builtins. Mikro runs exactly that and refuses everything else on purpose. No JIT, no threads, no locale tables, no TLS, no eval.

That floor is what pays for the numbers: ~10 ms from exec to first record where Node 26 needs ~44 ms, ~4.1 MB resident at idle where Node sits at ~51 MB, one ~1.5 MB file versus a 100+ MB runtime. The price is the interpreter: CPU-bound JS runs 1.2x–83x slower than V8.

The full loop from binary to deployed service is [Run your own app](https://mikrosuite.com/mikro/docs/getting-started/run-your-app/).

## Quick start

```sh
# download the release binary (uncomment your platform)
curl -sSL -o mikro https://releases.mikrosuite.com/mikro_latest_x86_64       # linux x86_64
# curl -sSL -o mikro https://releases.mikrosuite.com/mikro_latest_aarch64    # linux aarch64
# curl -sSL -o mikro https://releases.mikrosuite.com/mikro_latest_macos_arm64 # macOS arm64
chmod +x mikro

# verify the download against the published sums (docs/release.md has
# the full check, incl. attestation for the CI-built lanes)
V=0.2.18   # the version you downloaded
curl -sSL -o mikro_SHA256SUMS.txt https://releases.mikrosuite.com/mikro_${V}_SHA256SUMS.txt
sha256sum -c --ignore-missing mikro_SHA256SUMS.txt

# or build from source (cc; kqueue path on macOS, epoll on Linux)
make && ./build/mikro --version

# produce the bundle, check it, run it
esbuild app.mjs --bundle --format=esm --platform=node --target=node24 --outfile=bundle.mjs
./mikro --check bundle.mjs   # parse-only profile check
./mikro bundle.mjs            # run it

# from a repo checkout, the live demo:
./build/mikro examples/todo-notes/todo-notes.mjs  # hosted tour: https://mikrosuite.com/mikro/docs/getting-started/tour/
```

## Build & run

```sh
make              # dev build (cc; kqueue path on macOS, epoll on Linux)
make dev          # the per-edit loop: --check + corpus byte-diff + live node oracle (seconds)
make test         # the corpus battery + 37 gates (node twins + the sidecar lane + live io + the example)
make verify       # the ship lane: trust + claims-check + vendor-check + t262 + asan + coverage + t262-sync
make check        # profile-check a file (parse-only)
make canary       # the full battery: cold-start, RSS, twins, t262 slice
make static       # Linux/Alpine static musl build (musl-gcc)
make static-arm64 # aarch64-linux-musl cross-build (zig cc)
```

## What Mikro runs

**The language** is a frozen ES2026 profile, enforced in two places: `mikro --check` at build time, and the VM itself at runtime. Both fail with a clear error at the exact line. The profile covers full async/await, generators and async generators (including `for await`), classes with static blocks and private names, the iterator protocol, and the ES2023–ES2026 surface real bundles use: `Object.groupBy`, `Promise.withResolvers`, iterator helpers, the Set methods, `Array.fromAsync`, `Array.prototype.at`, the typed-array base64/hex API. All of it is byte-verified against Node.

**The builtins** mirror Node's shapes on purpose — the headline modules are in the bullet list above, and [docs/modules.md](docs/modules.md) has every one. `Date` is the one builtin with a visibly narrower shape: UTC-only, `Date.parse` takes strict ISO, `getTimezoneOffset` answers 0. Every intentional difference is mapped in [docs/deviations.md](docs/deviations.md).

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

- `Intl`, `Temporal`, `String.prototype.normalize`, `String.prototype.isWellFormed`
- `Atomics`, `SharedArrayBuffer`, `ShadowRealm`, `DisposableStack`
- `node:test`, `node:worker_threads`, the node streams API — including `fs.createReadStream`/`createWriteStream` (bounded positional reads ride `FileHandle.read(buffer, offset, length, position)`; there is no line-streaming for files)
- npm / CJS resolution (`require`, `createRequire`)

Runtime:

- TLS built into the binary — `https://` rides `MIKRO_HTTPS_MAP`
<!-- profile-exclusions:end -->

Why those are out:

| On the list | Why |
|---|---|
| `eval`, `new Function`, WebAssembly | No runtime code generation, period — it keeps the binary auditable |
| computed `import` | Bundler model — every import resolves statically to the bundle or the builtins registry |
| `Proxy`, `Reflect`, `BigInt`, Annex B lookups | No observed usage in real bundles; a conservative runtime skips them |
| sloppy mode, `with`, the `%Function%` family | Every module runs in strict mode; the Function constructor is eval with different syntax |
| `class X extends Array` | Refused at class definition; the `@@species` protocol still works on the shipped built-in carriers |
| RegExp lookbehind, named groups, `v`/`d` flags, multi-digit backrefs | Conservative engine — refused at parse time, never a wrong match |
| `Intl`, `Temporal`, `String.prototype.normalize`, `String.prototype.isWellFormed` | No Unicode normalization tables are carried, so `normalize` is absent with them. `isWellFormed` is absent too — the name does not exist. Full Unicode case mapping still ships; `localeCompare` exists and compares by UTF-16 code units, locale-independent (see docs/deviations.md §35) |
| `Atomics`, `SharedArrayBuffer`, worker threads | Single-threaded by design; concurrency is processes |
| the node streams API, `node:test` | Chunked live responses and streaming fetch bodies cover what bundled code actually does |
| npm / CJS resolution | The bundle is the dependency list — bundles, not resolvers |
| TLS in the binary | Out permanently — `https://` rides `MIKRO_HTTPS_MAP` (a loopback TLS forwarder) |

Refusals are plain errors: `new Function` → TypeError (`is not a constructor`); a computed `import` → SyntaxError naming the refusal; `require` is simply absent; node streams → SyntaxError listing the legal alternatives. If something is on the list, mikro stops at the exact line and tells you.

One narrow exception is opt-in by the operator: `process.spawnSelf` (`MIKRO_ALLOW_REEXEC=1`) lets mikro start a second mikro process of the same binary — a different script, hard limits, wall-clock kill, rusage back. It is not `child_process`, it takes no argv beyond one script path, and it cannot run anything but the same binary.

## Environment variables

Mikro reads a small set of environment variables of its own; everything else passes through to `process.env` unchanged. The operator-facing ones:

- `MIKRO_HTTPS_MAP` — map `https://` hosts to loopback TLS forwarders; unmapped hosts fail closed
- `MIKRO_MAX_CONN` — connection-table cap (default `256`); overflow is answered with a clean `503` + `Retry-After`, never a silent drop
- `MIKRO_MAX_REQUEST_BYTES` — request-body cap (default `4194304`, 4 MB); overflow is refused with `413`
- `MIKRO_ALLOW_REEXEC=1` — operator opt-in for `process.spawnSelf` (MolnOS Functions)

Invalid values for the numeric knobs are a loud `exit 2` at boot, never silent fallbacks. The complete list — including the diagnostic knobs (`MIKRO_GC`, `MIKRO_GC_TRACE`, `MIKRO_GC_EAGER`, `MIKRO_ERRPOS`, ...) — is in [Run your own app — Knobs baked into the binary](https://mikrosuite.com/mikro/docs/getting-started/run-your-app/#knobs-baked-into-the-binary).

## Conformance

Mikro is checked against Node 26. CI diffs the corpus (116 files, 113 byte-pinned transcripts) and the census packages against Node 26 and fails on any difference. The fuzzer runs 1000 seeds, the ASan battery passes, and test262 runs in-slice: all 36,074 vendored test262 tests, every one with a pinned outcome, zero unexplained. `make test` replays the corpus byte-diffs locally.

- The method: [docs/testing.md](docs/testing.md)
- Every intentional difference, mapped to source and test pins: [docs/deviations.md](docs/deviations.md)
- The census, including what could not run and why: [test/vendor/README.md](test/vendor/README.md)
- The recipe for your own package's mikro lane: [Testing your app on Mikro](https://mikrosuite.com/mikro/docs/guides/testing-your-bundle/)

The package gates are boot canaries: the real bundle starts and answers, or dies with the same bytes Node produces. They are not package validation.

## Benchmarks

Measured 2026-12-16 on macOS, node v26.15.0, medians. The table is maintained by hand, not regenerated in CI. Reproduce it with `make canary` and `make piko-bench`. The full tables, losses included, are in [docs/src/content/docs/reference/benchmarks.md](docs/src/content/docs/reference/benchmarks.md).

| | Mikro | Node 26 | Ratio |
|---|---|---|---|
| Cold start, boot to first record | ~10 ms | ~44 ms | **~4.4x faster** |
| Resident memory, idling | ~4.1 MB | ~51 MB | **~12x smaller** |
| Download size | 526 KiB gzipped | 55.7 MB (v26.15.0 tarball) | **~108x smaller** |
| On disk | 1265 KiB — one file | ~211 MB, 5,829 files | **~171x smaller** |
| CPU-bound JS (JSON, regexes) | — | — | 1.2x–83x slower |
| fs-bound work (writes, reopen cycles) | — | — | at par to ~1.6x slower |
| HTTP server (`wrk`, on healthy CI runners) | — | — | 1.7x–2.4x throughput; baseline swings 2x+ |

Mikro wins on startup and footprint, pays the interpreter tax on CPU-bound code, and runs fs-bound work at or near par. If your workload needs raw request throughput or heavy JS compute, use Node.

## What Mikro is not

- **Not a JIT, and never will be.** CPU-bound JS (JSON parsing, regex-heavy work) runs through a bytecode interpreter at 1.2x–83x of V8's cost. If that is your workload, use Node.
- **Not the full Node API.** The builtins cover what bundled server code actually uses; the exclusion list above is the contract, not a bug list.
- **Not package validation.** The package gates prove a bundle boots and answers. Deep conformance belongs to each package's own mikro lane (see above).
- **Not audited.** Mikro is not independently audited; it is not suitable for production secrets, regulated data, or hostile multitenancy until 1.0. See [SECURITY.md](SECURITY.md).

## License

MIT — see [LICENSE](LICENSE).
