/* async-fetch-gate — the G3 verdict's executable row.
 *
 * 10 staggered fetches fire concurrently; the wall time must land
 * near the slowest (≈500 ms), not the sum (2750 ms). Promises are
 * awaited via Promise.all, so the output order is the issue order —
 * deterministic under both engines. A serialized engine prints
 * "overlap no" and exits 1 (loud, not a diff he-said).
 * Also pins a racing pair and a rejection leg, byte-identically. */
import http from "node:http";

const delays = [50, 100, 150, 200, 250, 300, 350, 400, 450, 500];
const server = http.createServer((req, res) => {
  const m = /[?&]d=(\d+)/.exec(req.url);
  const d = m ? Number(m[1]) : 0;
  setTimeout(() => {
    res.writeHead(200, { "Content-Type": "text/plain", "Content-Length": 2 });
    res.end("ok");
  }, d);
});

server.listen(0, "127.0.0.1", async () => {
  const port = server.address().port;
  const t0 = Date.now();
  const results = await Promise.all(
    delays.map((d) => fetch(`http://127.0.0.1:${port}/?d=${d}`).then((r) => r.status))
  );
  const elapsed = Date.now() - t0;
  console.log("statuses", results.join(","));
  console.log("overlap", elapsed < 1500 ? "yes" : "no");

  /* a racing pair: two independent exchanges, both settle */
  const pair = await Promise.all([
    fetch(`http://127.0.0.1:${port}/?d=20`).then((r) => r.status),
    fetch(`http://127.0.0.1:${port}/?d=30`).then((r) => r.status),
  ]);
  console.log("pair", pair.join(","));

  /* a rejection leg: a closed port rejects with TypeError on both */
  try {
    await fetch(`http://127.0.0.1:1/nope`);
    console.log("rejection none");
  } catch (e) {
    console.log("rejection", e.name);
  }

  server.close();
  process.exit(elapsed < 1500 ? 0 : 1);
});
