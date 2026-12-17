---
title: What is Mikro?
description: The case for mikro in one minute — measured Node parity, fast small-deployment boots, no dynamic code, explicit refusals.
---

You write Node-shaped JavaScript, bundle it to one file with
esbuild, and ship that file plus one small binary: fully static
on Linux (1510 KiB x86_64 musl, 1383 KiB aarch64, measured
2026-12-16 — nothing is loaded after exec) and native on macOS
(arm64, 1265 KiB stripped, measured 2026-12-17). No
`node_modules`, no native addons, no runtime downloads — the
process that boots is the entire software bill of materials.

Mikro is built for the case where the machine is yours, the code
is known, and the job is small and always on: an edge service, an
internal control plane, a database sidecar, a scheduled worker.

## In one minute

- **Node-shaped by measurement.** The builtin surface (`node:fs`, `node:http`, `node:crypto`, `fetch`, `Buffer`, `Promise`, …) is the part real bundles actually touch, verified byte-for-byte against Node 26 LTS on every commit. Where mikro differs from Node, the difference is written down, tested, and listed in [the README](https://github.com/mikaelvesavuori/mikro/blob/main/README.md#what-mikro-doesnt-run).
- **Fast at small deploys.** Boots in ~10 ms and idles at ~4.1 MB; CI fails the build if either regresses. CPU-bound loops pay an interpreter tax; [the benchmarks](../reference/benchmarks/) print those tiers too.
- **No dynamic code.** No `eval`, no `new Function`, no runtime-resolved imports. A running process cannot acquire code it did not start with.
- **Explicit at its edges.** Anything outside the profile fails with a specific error at the exact line — parse-time where possible. `SyntaxError: dynamic import is not in the Mikro profile — only a single literal builtin specifier is accepted (runtime-resolved loading is out permanently)`. If mikro cannot run your code correctly, it refuses to run it.

## Build and run

```sh
make # dev build (cc; kqueue on macOS, epoll on Linux)
make test # the corpus + the parity gates
make static # Linux/Alpine static musl build
./build/mikro bundle.mjs
```

The exclusion list of record is
[README.md](https://github.com/mikaelvesavuori/mikro/blob/main/README.md) in the repository;
this site is its plain-language rendering. When you are ready to run
your own code, the loop is on [Run your own app](run-your-app/).
