// The route table — no framework, one handler with an explicit ladder.
// Every response body here is engine-agnostic and wall-clock-free, which is
// what lets test/examples-gate byte-pin the whole transcript under both
// engines. Volatile data (host metrics) is quarantined in /metrics, which is
// deliberately not pinned.

import { existsSync, statSync } from "node:fs";
import os from "node:os";
import { summarize } from "./stats.js";
import { exportTodos, exportDigest } from "./export.js";
import { signatureOk, idempotencyKey } from "./webhook.js";
import { Store } from "./store.js";

const MAX_PATTERN_LENGTH = 200;

export function createHandler(store, config) {
  function readBody(req, onDone) {
    const chunks = [];
    let size = 0;
    let tooBig = false;
    req.on("data", (chunk) => {
      size += chunk.length;
      if (size > config.maxBodyBytes) tooBig = true;
      else chunks.push(chunk);
    });
    req.on("end", () => {
      if (tooBig) return onDone(null, true);
      onDone(Buffer.concat(chunks), false);
    });
  }

  return function handler(req, res) {
    const url = new URL(req.url, `http://${config.host}:${config.port}`);
    const pathname = url.pathname;

    function sendJson(status, obj) {
      const body = JSON.stringify(obj);
      res.statusCode = status;
      res.setHeader("Content-Type", "application/json");
      res.setHeader("Content-Length", String(Buffer.byteLength(body)));
      res.end(body);
      console.log(`${req.method} ${pathname} ${status}`);
    }

    if (req.method === "GET" && pathname === "/health") {
      return sendJson(200, { status: "ok", todos: store.todos.length });
    }

    if (req.method === "GET" && pathname === "/todos") {
      return sendJson(200, { todos: store.todos });
    }

    if (req.method === "POST" && pathname === "/todos") {
      return readBody(req, (raw, tooBig) => {
        if (tooBig) return sendJson(413, { error: "payload too large" });
        let parsed;
        try {
          parsed = JSON.parse(raw.toString("utf8"));
        } catch {
          return sendJson(400, { error: "invalid json body" });
        }
        const text = typeof parsed?.text === "string" ? parsed.text.trim() : "";
        if (text.length === 0) {
          return sendJson(400, { error: 'expected { "text": string }' });
        }
        sendJson(201, store.add("api", text));
      });
    }

    const doneMatch = /^\/todos\/(\d+)\/done$/.exec(pathname);
    if (req.method === "POST" && doneMatch) {
      const todo = store.markDone(Number(doneMatch[1]));
      if (!todo) return sendJson(404, { error: "todo not found" });
      return sendJson(200, todo); // idempotent: repeating the POST answers the same
    }

    if (req.method === "GET" && pathname === "/todos/search") {
      const q = url.searchParams.get("q");
      if (!q) return sendJson(400, { error: "expected ?q=" });
      if (q.length > MAX_PATTERN_LENGTH) return sendJson(400, { error: "search pattern too long" });
      let re;
      try {
        re = new RegExp(q, "i");
      } catch {
        return sendJson(400, { error: "invalid search pattern" });
      }
      return sendJson(200, { todos: store.todos.filter((todo) => re.test(todo.text)) });
    }

    if (req.method === "GET" && pathname === "/todos/stats") {
      return sendJson(200, summarize(store.todos));
    }

    if (req.method === "GET" && pathname === "/export") {
      return exportDoc();
    }

    if (req.method === "POST" && pathname === "/webhook") {
      return readBody(req, (raw, tooBig) => {
        if (tooBig) return sendJson(413, { error: "payload too large" });
        if (!signatureOk(raw, req.headers["x-signature"], config.webhookSecret)) {
          return sendJson(401, { error: "invalid signature" });
        }
        let parsed;
        try {
          parsed = JSON.parse(raw.toString("utf8"));
        } catch {
          return sendJson(400, { error: "invalid json body" });
        }
        if (typeof parsed?.event !== "string" || parsed.event.length === 0) {
          return sendJson(400, { error: 'expected { "event": string }' });
        }
        const key = idempotencyKey(parsed);
        if (key && store.seenBefore(key)) {
          // At-least-once delivery: this exact event already landed.
          return sendJson(200, { deduped: true });
        }
        if (key) store.remember(key);
        sendJson(201, store.add("webhook", parsed.event));
      });
    }

    if (req.method === "GET" && pathname === "/metrics") {
      // The deliberately live endpoint — host metrics are volatile by nature
      // and are not part of the byte-pinned transcript.
      return sendJson(200, {
        platform: os.platform(),
        totalmem: os.totalmem(),
        freemem: os.freemem(),
        loadavg: os.loadavg(),
        osUptime: Math.floor(os.uptime()),
        rss: process.memoryUsage().rss,
        storeBytes: existsSync(config.dataFile) ? statSync(config.dataFile).size : 0,
        schema: Store.SCHEMA_VERSION
      });
    }

    return sendJson(404, { error: "not found" });

    async function exportDoc() {
      const { etag, length } = await exportDigest(store);
      res.writeHead(200, {
        "Content-Type": "application/x-ndjson",
        "Content-Disposition": 'attachment; filename="todo-notes-export.jsonl"',
        "Content-Length": String(length),
        "ETag": etag
      });
      // Stream the lines straight off the async generator; the same
      // generator already hashed these exact bytes for the ETag.
      for await (const line of exportTodos(store)) res.write(line);
      res.end();
      console.log(`${req.method} ${pathname} 200`);
    }
  };
}
