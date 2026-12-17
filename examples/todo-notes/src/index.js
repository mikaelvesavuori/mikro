#!/usr/bin/env node
// todo-notes — the flagship mikro demo.
//
// A small, real HTTP todo/notes API with durable state, an HMAC-verified
// webhook ingest (idempotent under at-least-once delivery), and a JSONL
// export. Authored as an ordinary Node project (see src/) and shipped as
// one esbuild bundle — that bundle is what mikro runs:
//
// ./build/mikro examples/todo-notes/todo-notes.mjs
//
// Probe it (from another terminal):
// curl -si http://127.0.0.1:4000/health
// curl -si -X POST -H 'Content-Type: application/json' \
// -d '{"text":"ship the demo"}' http://127.0.0.1:4000/todos
// curl -si http://127.0.0.1:4000/todos # todos are durable on disk
//
// The webhook route expects an HMAC-SHA256 signature in `X-Signature`
// (format `sha256=<hex>` over the raw body) — the shape GitHub/Stripe use —
// and dedupes on `${event}:${id}`, so a redelivered webhook answers
// `200 {"deduped":true}` instead of double-inserting. See docs/public/tour.md
// for the full signed-curl walkthrough and the live /metrics endpoint.
//
// Configuration (environment):
// port listen port (default 4000)
// host listen host (default 127.0.0.1)
// TODO_NOTES_DATA path of the JSON store (default ./todo-notes-data.json)
// WEBHOOK_SECRET HMAC key for /webhook — the default below is a demo
// constant, never a deployment secret
//
// The same bundle runs under node (`node examples/todo-notes/todo-notes.mjs`)
// — the builtin surface mikro implements is the one real bundles touch,
// verified against the Node 26 LTS oracle. What differs is everything else:
// boot time, RSS, and the absence of eval/new Function anywhere in the
// process. See docs/public/tour.md §6 for the twin-check.

import http from "node:http";
import { pathToFileURL } from "node:url";
import { loadConfig } from "./config.js";
import { Store } from "./store.js";
import { createHandler } from "./routes.js";

export function main(env = process.env) {
  const config = loadConfig(env);
  const store = new Store(config.dataFile);
  const app = http.createServer(createHandler(store, config));
  app.listen(config.port, config.host, () => {
    console.log(`todo-notes listening on http://${config.host}:${config.port}`);
  });
  // Graceful shutdown: drain in-flight requests, exit 0.
  const shutdown = () => app.close(() => process.exit(0));
  process.on("SIGINT", shutdown);
  process.on("SIGTERM", shutdown);
  return app;
}

// Main-module check — the pattern MolnOS bundles use to decide between
// "run as the CLI" and "import as a library". mikro keeps argv[1] exactly
// as-passed (import.meta.url = `file://<as-passed>`), while node resolves
// argv[1] to an absolute path — so accept either shape, or neither engine
// would fire on relative invocations in the other engine's eyes.
const invokedAsMain =
  import.meta.url === `file://${process.argv[1]}` ||
  import.meta.url === pathToFileURL(process.argv[1]).href;
if (invokedAsMain) main();
