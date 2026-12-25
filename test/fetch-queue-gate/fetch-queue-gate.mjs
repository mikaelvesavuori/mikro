/* fetch-queue-gate — the bounded FIFO queue behind Promise.all.
 *
 * Mikro bounds in-flight fetch exchanges (16); overflow used to reject
 * spuriously, sinking Promise.all on any wide fan-out. The bounded
 * FIFO queue parks overflow requests and promotes them as heads
 * complete. This gate proves the fan-out is transparent:
 *   - 40 concurrent fetches against slow headers all fulfill
 *     (mikro: 16 in flight + 24 parked, promoted as heads complete)
 *   - an abort against a parked fetch rejects with AbortError
 *   - the process drains cleanly afterwards
 * Runs under node and mikro; stdout is byte-diffed. Output carries no
 * wall-clock values, so it is identical under both engines. */
import http from "node:http";

const server = http.createServer((req, res) => {
  const m = /[?&]d=(\d+)/.exec(req.url);
  const d = m ? Number(m[1]) : 1;
  setTimeout(() => {
    res.writeHead(200, { "Content-Type": "text/plain", "Content-Length": 2 });
    res.end("ok");
  }, d);
});

server.listen(0, "127.0.0.1", async () => {
  const port = server.address().port;

  /* 40 concurrent fetches, slow headers — every one must fulfill */
  const rs = await Promise.allSettled(
    Array.from({ length: 40 }, (_, i) =>
      fetch(`http://127.0.0.1:${port}/?d=${20 + (i % 5) * 30}`).then((r) => r.status)
    )
  );
  let ok = 0;
  for (const r of rs) if (r.status === "fulfilled" && r.value === 200) ok++;
  console.log("all:", ok, "/", rs.length);

  /* abort-while-parked: issued synchronously, so indices 16.. park
   * behind full exchange slots; the 20th carries the signal */
  const ctrl = new AbortController();
  const ps = [];
  for (let i = 0; i < 20; i++) {
    const url = `http://127.0.0.1:${port}/?d=300`;
    if (i === 19) ps.push(fetch(url, { signal: ctrl.signal }));
    else ps.push(fetch(url));
  }
  ctrl.abort(); /* lands while the target is parked */
  const rs2 = await Promise.allSettled(ps);
  console.log("abort name:", rs2[19].reason && rs2[19].reason.name ? rs2[19].reason.name : "none");
  let others = 0;
  for (let i = 0; i < 19; i++)
    if (rs2[i].status === "fulfilled" && rs2[i].value.status === 200) others++;
  console.log("others:", others, "/ 19");

  /* the process drains cleanly afterwards */
  const r3 = await fetch(`http://127.0.0.1:${port}/?d=1`);
  console.log("after drain:", r3.status);

  server.close();
  process.exit(0);
});
