---
title: The 60-second tour
description: Run the flagship example — an HTTP JSON API with durable state and an HMAC-verified webhook — byte-identical under mikro and Node.
---

You wrote Node-shaped JavaScript. You bundled it to one file with
esbuild. Here is what Mikro does with it, start to finish, on your
machine.

Everything on this page is reproducible from the repository root
(`git clone https://github.com/mikaelvesavuori/mikro && cd mikro`),
running `./build/mikro` after `make`. Every output block below is
copied from a real run — the same bytes are pinned in CI
(`test/examples-gate/expected.txt`, gated by `make examples-gate`).

## 1. Run the flagship demo

`examples/todo-notes/` is the demo: a small, real todo/notes HTTP
API with durable state, an HMAC-verified webhook ingest and a JSONL
export. It is authored as an ordinary multi-file Node project
(`src/*.js`, `package.json`, no framework, no dependencies in the
bundle) and shipped as one committed esbuild bundle — that bundle is
what mikro runs:

```sh
make # cc; you need this once
./build/mikro examples/todo-notes/todo-notes.mjs &
```

```text
todo-notes listening on http://127.0.0.1:4000
```

The bundle in the repo is the exact artifact the gates run. If you
edit `src/`, rebuild and re-pin in the same commit — or just let
`make examples-bundle` tell you the committed bundle no longer
matches `src/` (it rebuilds with the pinned esbuild and byte-diffs,
without overwriting anything).

Parse-only profile enforcement is one flag away:
`./build/mikro --check examples/todo-notes/todo-notes.mjs` prints
`examples/todo-notes/todo-notes.mjs: profile ok` and exits 0. Feed it
a file using something outside the frozen ES2026 profile and you get
the refusal at the exact line, never a misparse:
`mikro: 14: SyntaxError: dynamic import is not in the Mikro profile — only a single literal builtin specifier is accepted (runtime-resolved loading is out permanently)`.

## 2. Probe it

```sh
curl -si http://127.0.0.1:4000/health
```

```text
HTTP/1.1 200 OK
Content-Type: application/json
Content-Length: 25
Connection: keep-alive

{"status":"ok","todos":0}
```

```sh
curl -si -X POST -H 'Content-Type: application/json' \
  -d '{"text":"ship the demo"}' http://127.0.0.1:4000/todos
curl -si -X POST -H 'Content-Type: application/json' \
  -d '{"text":"water the plants"}' http://127.0.0.1:4000/todos
```

```text
HTTP/1.1 201 Created
Content-Type: application/json
Content-Length: 59
Connection: keep-alive

{"id":1,"source":"api","text":"ship the demo","done":false}
HTTP/1.1 201 Created
Content-Type: application/json
Content-Length: 62
Connection: keep-alive

{"id":2,"source":"api","text":"water the plants","done":false}
```

```sh
curl -si http://127.0.0.1:4000/todos
```

```text
HTTP/1.1 200 OK
Content-Type: application/json
Content-Length: 134
Connection: keep-alive

{"todos":[{"id":1,"source":"api","text":"ship the demo","done":false},{"id":2,"source":"api","text":"water the plants","done":false}]}
```

Search (a plain user-compiled `RegExp`; invalid patterns get a 400,
not a crash):

```sh
curl -si "http://127.0.0.1:4000/todos/search?q=ship"
curl -si "http://127.0.0.1:4000/todos/search?q=%5B"
```

```text
HTTP/1.1 200 OK
Content-Type: application/json
Content-Length: 71
Connection: keep-alive

{"todos":[{"id":1,"source":"api","text":"ship the demo","done":false}]}
HTTP/1.1 400 Bad Request
Content-Type: application/json
Content-Length: 34
Connection: keep-alive

{"error":"invalid search pattern"}
```

Mark a todo done. The endpoint is idempotent — call it again and it
answers the same thing, byte for byte:

```sh
curl -si -X POST http://127.0.0.1:4000/todos/1/done
```

```text
HTTP/1.1 200 OK
Content-Type: application/json
Content-Length: 58
Connection: keep-alive

{"id":1,"source":"api","text":"ship the demo","done":true}
```

Aggregates, via `Object.groupBy`:

```sh
curl -si http://127.0.0.1:4000/todos/stats
```

```text
HTTP/1.1 200 OK
Content-Type: application/json
Content-Length: 62
Connection: keep-alive

{"total":2,"open":1,"done":1,"bySource":{"api":2,"webhook":0}}
```

## 3. Export

`GET /export` streams the store as JSON Lines — one object per line —
with an `ETag` (SHA-256 of the exact body) so caches and scripts can
tell a re-export from a changed one without parsing it:

```sh
curl -si http://127.0.0.1:4000/export
```

```text
HTTP/1.1 200 OK
Content-Type: application/x-ndjson
Content-Disposition: attachment; filename="todo-notes-export.jsonl"
Content-Length: 122
ETag: "d3b43f1550007c740759958ece0b7bb8a6459fdac1e46c408e4ffccac9fabcaa"
Connection: keep-alive

{"id":1,"source":"api","text":"ship the demo","done":true}
{"id":2,"source":"api","text":"water the plants","done":false}
```

The export is produced by an async generator (`for await`) and hashed
once for the ETag, which makes the whole path — generator, encoder,
hash — part of the byte-pinned transcript.

## 4. Verify the webhook path (and its refusal)

`/webhook` is the shape GitHub/Stripe send: an HMAC-SHA256 signature
in `X-Signature: sha256=<hex>` over the raw body. The demo's signing
secret is a constant in the file (`insecure-demo-secret`) — it is a
teaching fixture, never a deployment secret. Sign a body with the
same key:

```sh
SIG=$(node -e 'console.log("sha256="+require("crypto")\
  .createHmac("sha256","insecure-demo-secret")\
  .update(process.argv[1]).digest("hex"))' \
  '{"event":"deploy","id":"demo"}')
curl -si -X POST -H 'Content-Type: application/json' \
  -H "X-Signature: $SIG" \
  -d '{"event":"deploy","id":"demo"}' http://127.0.0.1:4000/webhook
```

```text
HTTP/1.1 201 Created
Content-Type: application/json
Content-Length: 56
Connection: keep-alive

{"id":3,"source":"webhook","text":"deploy","done":false}
```

Stripe-style delivery is at-least-once, so the demo dedupes on
`${event}:${id}` and persists the seen set with the store. Redeliver
the exact same signed request:

```text
HTTP/1.1 200 OK
Content-Type: application/json
Content-Length: 16
Connection: keep-alive

{"deduped":true}
```

Forgery gets nothing — a bare 401 and no detail:

```text
HTTP/1.1 401 Unauthorized
Content-Type: application/json
Content-Length: 29
Connection: keep-alive

{"error":"invalid signature"}
```

## 5. Kill it, restart it, your data is still there

State lives in one JSON file (`./todo-notes-data.json` by default;
`TODO_NOTES_DATA=/path/to/store.json` to move it). Kill the process
and start it again, then ask for everything:

```sh
curl -si http://127.0.0.1:4000/todos
```

```text
HTTP/1.1 200 OK
Content-Type: application/json
Content-Length: 190
Connection: keep-alive

{"todos":[{"id":1,"source":"api","text":"ship the demo","done":true},{"id":2,"source":"api","text":"water the plants","done":false},{"id":3,"source":"webhook","text":"deploy","done":false}]}
```

The process died and nothing was lost — not the todos, and not the
webhook idempotency set:

```sh
# re-deliver the same signed webhook after the restart
curl -si -X POST -H 'Content-Type: application/json' \
  -H "X-Signature: $SIG" \
  -d '{"event":"deploy","id":"demo"}' http://127.0.0.1:4000/webhook
```

```text
HTTP/1.1 200 OK
Content-Type: application/json
Content-Length: 16
Connection: keep-alive

{"deduped":true}
```

The deployment story: one static binary, one
process, one file of state, boots in ~10 ms, auditable syscalls.
Nothing else is running and nothing else is loaded.

## 6. The same bundle, under Node

That exact bundle runs under node too —
`node examples/todo-notes/todo-notes.mjs` — and answers with the same
status lines, the same header order, the same bodies and the same
ETag.

The only wire-level difference anywhere in the transcript is that
Node's responses carry `Date:` and `Keep-Alive:` headers and
Mikro's don't. That is the whole divergence story, and CI pins it.

`make examples-gate` boots the service under both engines, twice
each. The second boot proves the store survived the process —
idempotency set included. The gate replays the identical curl
sequence and byte-diffs the transcripts: identical after filtering
exactly those two volatile headers, and mikro's transcript is also
byte-diffed against `test/examples-gate/expected.txt`.

`/metrics` is deliberately not pinned: its values (`os.loadavg`,
`freemem`, uptime) are host-volatile by nature. On your machine it
answers something like:

```text
{"platform":"darwin","totalmem":25769803776,"freemem":136134656,"loadavg":[4.61,3.54,4.35],"osUptime":1761176,"rss":6750208,"storeBytes":0,"schema":1}
```

`rss` is the process's resident set, read straight off the OS — mikro reports
`process.memoryUsage` from the same sources node does.

### What you don't get

`eval`, `new Function`, runtime-resolved imports, a resolver,
`node_modules`, native addons, TLS inside the binary. What you
get is the measured, Node-shaped builtin surface —
`node:fs`, `node:http`, `node:crypto`, `fetch`, `Buffer` — verified
byte-for-byte against Node 26 LTS, plus an SBOM that is
one entry long: the binary you just ran. Every refusal is documented —
[the README](https://github.com/mikaelvesavuori/mikro/blob/main/README.md#what-mikro-doesnt-run) lists each one
with its exact error text.

## 7. What's in the bundle — and what isn't

The demo is a slice of the surface. The corpus, the gates and the
fuzzer are the verification (`make test`; claims are reconciled
against them in the README's exclusion list). This table is the map:

| In the demo | Where |
|---|---|
| async/await, template literals, destructuring, optional chaining, `??` | everywhere |
| classes: instance/static fields, a static block, a computed `*[Symbol.iterator]` method | `src/store.js` |
| custom iterable + `for...of` (the `@@iterator` protocol) | `src/store.js`, used by `src/export.js` |
| async generators + `for await` | `src/export.js` |
| `Object.groupBy` | `src/stats.js` |
| user-compiled `RegExp` behind a `try/catch` | `src/routes.js` (`/todos/search`) |
| `node:crypto` — `createHmac`, `timingSafeEqual`, `createHash` (ETag) | `src/webhook.js`, `src/export.js` |
| `node:fs` sync — `readFileSync`, `writeFileSync`, `existsSync`, `mkdirSync`, `statSync` | `src/store.js`, `/metrics` |
| `node:http` server — chunked responses, `res.write` | `src/routes.js` (`/export`) |
| `node:url` — global `URL` + `searchParams`, `pathToFileURL` | `src/routes.js`, `src/index.js` |
| `process.env`, `process.argv`, `process.on('SIGINT'\|'SIGTERM')`, `process.exit` | `src/index.js` |
| `import.meta.url` (the main-module check — the pattern MolnOS bundles use) | `src/index.js` |
| `#!` hashbang on byte 0, stripped per §12.4.2 before parsing | `src/index.js` → bundle byte 0 |
| `node:os` — the five supported functions: `platform`, `totalmem`, `freemem`, `loadavg`, `uptime` | `/metrics` |
| `process.memoryUsage` — the `rss` figure behind `/metrics`; node-shaped `{rss, heapTotal, heapUsed, external, arrayBuffers}`, read straight off the OS — host-volatile, so never byte-pinned | `src/routes.js` (`/metrics`) |

And deliberately **not** in the demo, because a concise demo is not the
place for it — each is proven or out-of-profile elsewhere:

| Not in the demo | Where it lives |
|---|---|
| `Date` / `Date.parse` | excluded on purpose: wall-clock would break the byte-pinned transcript; when used, `Date` is UTC-only (`getTimezoneOffset` answers 0); proven in the corpus |
| `fetch` (client) + `AbortController` | the live-response and streaming-body work, fetch-gate |
| `dns`, `node:net` sockets, WebSocket server upgrade | the live-io substrate, net/ws gates |
| live SSE flush | sse-gate (the chunked response tier) — `/export` demonstrates chunked `res.write` deterministically instead |
| `aes-256-gcm`, `scrypt` | the crypto census — the demo needed only HMAC and SHA-256 |
| `BigInt`, `Proxy`/`Reflect`, the streams API | absent by design — the exclusion list (the README) says so, with exact refusal texts |
| RegExp lookbehind, named groups, multi-digit backrefs | the conservative engine tier — corpus; the demo compiles only simple patterns |
| Descriptors, the `Object` integrity family, `WeakRef`, `Promise.withResolvers`, top-level await | the descriptor, coverage and error-handling corpus files |
| CJS interop in the bundle (esbuild's `__commonJS` prelude) | the package census — every vendored bundle in `test/vendor/` |
| Timers, `node:events` | the nextTick/timer ordering corpus files and the events corpus files; nothing in the demo ticks on purpose |

## Where to go next

- [Run your own app](run-your-app/) — take the same loop to your own code: bundle, check, run, HTTPS, deploy.
- [What mikro supports](../reference/supported/) — the surface table, in plain terms.
- [Benchmarks](../reference/benchmarks/) — the measured numbers, including where mikro loses.
- [README.md](https://github.com/mikaelvesavuori/mikro/blob/main/README.md#what-mikro-doesnt-run) — every intentional difference, with exact error texts.
- `examples/todo-notes/` — the demo (source, bundle, how to rebuild).
- `test/examples-gate/` — the gate and its pin.
