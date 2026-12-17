// The export path: JSON Lines via an async generator, one encoded chunk
// per line, hashed once for the ETag and then streamed to the response.
// Two passes, both driven by the same generator: an async generator
// + `for await` produces the backup one encoded line at a time.

import { createHash } from "node:crypto";

export async function* exportTodos(store) {
  for (const todo of store) {
    yield JSON.stringify(todo) + "\n";
  }
}

export async function exportDigest(store) {
  // Pass 1: hash the exact bytes that will go on the wire. JSON.stringify
  // is ASCII-stable here (ids, sources, keyword field names) but the hash
  // input is the real rendered body, not an approximation of it.
  let body = "";
  for await (const line of exportTodos(store)) body += line;
  const etag = `"${createHash("sha256").update(body, "utf8").digest("hex")}"`;
  // Buffer.byteLength is the canonical Content-Length source (utf8 bytes,
  // not string code units) and is the same call the JSON routes use.
  return { etag, length: Buffer.byteLength(body, "utf8") };
}
