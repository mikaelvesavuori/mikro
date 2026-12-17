---
title: Benchmarks
description: The measured numbers — cold start, memory, binary size, CPU-bound and fs-bound tiers, HTTP throughput — including where mikro loses.
---

Three rules for reading these: micro-ratios against Node depend on
which machine ran them (we name the environment), absolute request
rates on shared CI runners swing far more than any code change,
and the numbers here are measured — reproduce them
with the commands below; nobody regenerates this page in CI.

## What mikro is fast at

Cold start. A static musl binary that boots, opens its files, and
serves:

| | Mikro | Node 26 | Ratio |
|---|---|---|---|
| Boot to first record written (macOS, node v26.15.0, medians of 7, 2026-12-16) | ~10 ms | ~44 ms | **~4.4x faster** |
| Resident memory, idling after a serve slice | ~4.1 MB | ~51 MB | **~12x smaller** |
| Download size | 526 KiB — `mikro_latest_macos_arm64.gz` | 55.7 MB (node-v26.15.0-darwin-arm64.tar.gz) | **~108x smaller** |
| On disk afterwards | 1265 KiB — one file | ~211 MB, 5,829 files — the node binary alone is 140.5 MB | **~171x smaller** |

That boot number is the one that decides deployments: it is why a
supervisor can afford one isolated mikro process per function and
why warm pooling is an optimization, not a lifeline.

## What mikro is slower at

CPU-bound JavaScript. Mikro is a bytecode interpreter with a small
by-value GC; Node runs a JIT. The JIT wins every CPU-shaped tier.

The below was measured on 2026-12-16 using macOS, node v26.15.0, medians of 5 rounds
(`PIKO_BENCH_ROUNDS=5`), same machine for both runtimes. Expect
your ratios to swing between machines and runs; the pattern is
stable.

The await-shaped rows pay for the steps the spec makes observable
on every public call (the then-family read laws, the capability
machinery). The regex tier is a deliberately minimal engine built
for correct matches, and the widest ratios on the board live there:

| tier | node us/op | mikro us/op | ratio |
|---|---|---|---|
| JSON parse, 200 records | ~92 | ~107 | ~1.2x |
| JSON round-trip, 200 records | ~121 | ~354 | ~2.9x |
| Regex-heavy TTL scan | ~0.03 | ~2.5 | ~83x |
| SHA-256, 256 bytes | ~0.44 | ~0.63 | ~1.4x |
| Deferred writes, 10k | ~2.5 | ~23 | ~9x |
| Lookups, 200 hits | ~1.0 | ~12 | ~12x |
| Reopen cycle, 25 round-trips | ~5.3 ms/cycle | ~5.4 ms | ~1.02x — Node edges it |
| Write-through, 250 commits | ~390 | ~630 | ~1.6x |
| Boot to first record (ms) | ~44 | ~10.5 | **~4.4x faster** |

Mikro cold-starts ~4.4x faster and the fs-bound rows run between
par and ~1.6x. The regex tier's wide ratios are what a
deliberately minimal engine costs.

If a tier ever needs to move again, the work is named in the engine:
the property store — a linear scan today — and the reaction
protocol's allocation shape. Both are straight-line optimizations,
not open problems.

## Verified on the shipped v0.1.0 binary

The tables above were measured on the dev build. On 2026-12-17 the
same battery (`tools/piko-bench.py`, medians of 5 rounds, transcripts
byte-identical in every round) ran against the **published v0.1.0
macOS artifact** — SHA256 `22600caf…` checked against
`release/mikro_0.1.0_macos_SHA256SUMS.txt`, so this is the file users
download — with node v26.15.0 on the same machine:

| tier | node | mikro v0.1.0 | ratio |
|---|---|---|---|
| Boot to first record | 43.5 ms | 10.4 ms | **~4.2x faster** |
| JSON parse, 200 records | 89.5 µs/op | 106.5 µs/op | 1.19x |
| JSON round-trip, 200 records | 118 µs/op | 352.7 µs/op | 2.99x |
| Regex-heavy TTL scan | 0.03 µs/op | 2.53 µs/op | 84x |
| SHA-256, 256 bytes | 0.44 µs/op | 0.61 µs/op | 1.39x |
| Deferred writes, 10k | 2.4 µs/op | 22.6 µs/op | 9.4x |
| Lookups, 200 hits | 1.0 µs/op | 11.9 µs/op | 11.8x |
| Write-through, 250 commits | 588 µs/op | 728 µs/op | 1.24x |
| Reopen cycle, 25 round-trips | 5.08 ms | 5.72 ms | 1.13x |

The documented pattern, reproduced by the release artifact: CPU-shaped
tiers land within the same bands as the 2026-12-16 dev-build tables
(the write-through gap even narrowed — that tier is disk-bound on both
sides), the fs-bound rows stay at or near par, and the boot win holds.
Day-to-day absolute numbers swing with the host (Node's write-through
moved 390→588 µs/op between the two runs on the same machine); the
pattern is what is stable, and the correctness transcripts were
byte-identical in both engines for all ten measured runs.

## HTTP throughput

A fully-buffered HTTP server under `wrk` (16 connections,
keep-alive, a hello route).

On healthy CI runners the ratio has printed 1.72x, 1.81x and
2.36x across three runs of the same code. The denominator swings
on its own — Node's throughput on a runner varies 2x+ by the hour —
so the ratio is not a stable number.

If your workload is a control plane in the tens-to-hundreds of
requests per second, the interpreter gap is invisible. If you are
shopping for a data plane, mikro is the wrong runtime.

## Where these come from

These tables are printed by the maintainer; nothing on this
page is regenerated by CI. The commands:

- `PIKO_BENCH_ROUNDS=5 make piko-bench` — the tier table over the real bundled PikoDB, transcripts byte-diffed between the two runtimes before any timing is printed.
- The throughput probe (CI's `throughput-probe` job) — the median of 3 wrk runs, with Node's live version printed alongside the result. In CI it is measurement-only: a failure means a server broke, not that the ratio regressed.
- The canary's cold-start and RSS budgets — CI enforces the budgets; the absolute numbers in the tables come from local runs.

If a number drifts, the correction is a PR against this file with
fresh measurements. The budgets are CI-enforced; this page is
hand-maintained and typically one release stale. Commits that move
a number say so in the message.
