# todo-notes

The flagship Mikro demo: a small, real todo/notes HTTP API with durable
state, an HMAC-verified webhook ingest (idempotent under at-least-once
delivery) and a JSON Lines export. Authored as an ordinary Node project,
shipped as **one esbuild bundle** — which is exactly how Mikro consumes
everything.

```text
src/            the source (ordinary multi-file ESM, no framework)
  index.js      entry — env config, wiring, graceful shutdown, import.meta main-check
  config.js     PORT / HOST / TODO_NOTES_DATA / WEBHOOK_SECRET (validated at boot)
  store.js      class Store — durable JSON document; instance/static fields,
                a static block, computed *[Symbol.iterator]()
  routes.js     the route ladder (no framework)
  stats.js      Object.groupBy projections
  export.js     JSONL export — async generator + `for await`, sha256 ETag
  webhook.js    HMAC-SHA256 verify (timingSafeEqual) + idempotency keys
todo-notes.mjs  the committed bundle — GENERATED, do not edit by hand
openapi.yaml    OpenAPI 3.1 contract for the HTTP API
```

## Run it

```sh
make                                         # from the repo root; once
./build/mikro examples/todo-notes/todo-notes.mjs
```

The same bundle runs under node:

```sh
node examples/todo-notes/todo-notes.mjs
```

Probe:

```sh
curl -si http://127.0.0.1:4000/health
curl -si -X POST -H 'Content-Type: application/json' \
  -d '{"text":"ship the demo"}' http://127.0.0.1:4000/todos
curl -si http://127.0.0.1:4000/todos
curl -si -X POST http://127.0.0.1:4000/todos/1/done
curl -si "http://127.0.0.1:4000/todos/search?q=ship"
curl -si http://127.0.0.1:4000/todos/stats
curl -si http://127.0.0.1:4000/export
curl -si http://127.0.0.1:4000/metrics     # volatile host metrics — never byte-pinned
```

Full walkthrough with real, byte-pinned output:
**[`docs/src/content/docs/getting-started/tour.md`](../../docs/src/content/docs/getting-started/tour.md)**.

Configuration: `PORT` (4000), `HOST` (127.0.0.1), `TODO_NOTES_DATA`
(`./todo-notes-data.json`), `WEBHOOK_SECRET`
(`insecure-demo-secret` — a demo constant, never a deployment secret).

## The bundle is a generated artifact

Edit `src/`, then rebuild and re-pin in the same commit:

```sh
npm --prefix examples/todo-notes install    # once; pins esbuild 0.28.2
make examples-bundle                        # rebuild + byte-diff vs the committed bundle
```

`make examples-bundle` never overwrites the committed artifact: it builds
into `build/` and fails if the bytes drift. If `src/` changed on purpose,
rebuild (`npm --prefix examples/todo-notes run build`), commit the new
`todo-notes.mjs` and re-pin `test/examples-gate/expected.txt` in the same
commit — `make examples-gate` tells you when the transcript moved.
`make test` never requires esbuild; the bundle is committed so the suite
stays offline and deterministic.

## Webhook signing

```sh
SIG=$(node -e 'console.log("sha256="+require("crypto")\
  .createHmac("sha256","insecure-demo-secret")\
  .update(process.argv[1]).digest("hex"))' \
  '{"event":"deploy","id":"demo"}')
curl -si -X POST -H 'Content-Type: application/json' \
  -H "X-Signature: $SIG" \
  -d '{"event":"deploy","id":"demo"}' http://127.0.0.1:4000/webhook
```

Delivery is at-least-once: the service persists a seen-set of
`${event}:${id}` and answers `200 {"deduped":true}` to redeliveries
(before and after restarts). Forged signatures get `401` and store
nothing.
