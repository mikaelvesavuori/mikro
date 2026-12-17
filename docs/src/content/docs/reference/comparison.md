---
title: Mikro vs Node, and vs QuickJS
description: How to choose between mikro, Node, and QuickJS — and why.
---

Two comparisons matter for this project. Everything else on the usual
"which JavaScript runtime" lists — MCU engines, AOT mobile runtimes,
compiled systems languages — is out of scope, not a real comparison:
mikro is a server/edge process for
Linux-class machines, not a microcontroller runtime, not a phone
runtime, and rewriting everything in Rust buys native speed a
control plane does not need.

Mikro's own column below is verified against this repository (`make
test`, CI). QuickJS and Node facts are from their public docs. For
measured JS-vs-node numbers see [the benchmarks](./benchmarks/).

## Mikro vs Node

Node is mikro's reference. Everything mikro does is measured against
Node 26, and every difference from it is written down and tested:

- **Choose Node when** the ecosystem is the point — you need npm at runtime, `eval`, some package that leans on `vm` or `node_modules`, or a library whose shape mikro refuses. Node is maximal compatibility with minimal per-line scrutiny.
- **Choose mikro when** your bundle is known, small and edge-shaped — an internal API, a sidecar, a worker. Mikro runs it byte-identically to Node (proven per package, in CI), in a single static binary with no runtime downloads, a one-entry software bill of materials on Linux, and explicit refusals instead of half-working corners.
- **How they fail differently.** Node accepts almost everything and fails deep; mikro accepts a measured surface and fails at the exact line. If mikro refuses your bundle, the refusal text names the tier — [the supported surface](./supported/) and [deviations](https://github.com/mikaelvesavuori/mikro/blob/main/docs/deviations.md) tell you why.
- **TLS.** mikro ships none, by design; Node ships everything. If you need HTTPS from inside the process, put an edge proxy in front of mikro (or map `https://` hosts with `MIKRO_HTTPS_MAP`) — that is the supported pattern, with concrete configs in [Run your own app](../getting-started/run-your-app/#serving-https).

## Mikro vs QuickJS

[QuickJS](https://github.com/quickjs-ng/quickjs) (quickjs-ng) is the
closest relative: a small, fast, MIT-licensed, embeddable engine
tracking the current ECMAScript spec, with a C API for embedding.

- **QuickJS is a library you embed.** You supply the I/O, the event loop, the crypto, the HTTP stack, the `print`. What you get is an engine in exchange for your own runtime work.
- **Mikro is a process you deploy.** Bundle your code, ship one static file, run it. `node:fs`, `node:http`, `node:crypto`, `fetch`, and friends are in the binary and byte-verified against Node 26.
- **Language breadth goes QuickJS's way.** It carries `Proxy`, `BigInt`, sloppy mode and near-full spec coverage — a bigger language than mikro's frozen profile. Mikro wins on runtime ground (that same Node-shaped surface, verified byte-for-byte) and on the evidence behind it (node-twin gates, differential fuzzing, ASan, a syscall census) — the evidence an engine leaves to whoever embeds it.
- **Failure modes.** QuickJS mostly accepts whatever the host binds. Mikro accepts a measured surface and refuses the rest, by design.
- **Pick QuickJS when** you're embedding JavaScript inside your own C/C++ program and want an engine, not a runtime. **Pick mikro when** you want the runtime and would rather have one static artifact than a build of bindings.

## A word on everything else

Hermes (React Native), Moddable XS and JerryScript (microcontrollers),
JavaScriptCore (browser engine), and Go/Rust (compiled systems
languages) all solve different problems on different hardware. If one of
those is your actual constraint — a phone, a sensor, a hard CPU budget —
that decides it before any property of mikro does. If your constraint is
"a known, small, always-on service that should boot fast and have an
auditable supply chain," that is the case mikro is built for.
