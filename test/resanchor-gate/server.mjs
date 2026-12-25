// res-anchor-gate — the v0.2.6/0.2.15-class use-after-free regression pin.
// mikro-only server: the handler returns, THEN a microtask churns the heap —
// the exact shape that killed production mikro 0.2.6 (response object only
// reachable from the connection struct while m_jobs_drain runs GC).
// Under MIKRO_GC_EAGER=1 every byte-safe point collects, so pre-fix this
// deterministically crashed inside m_object_find (SIGSEGV). The gate asserts
// the fixed build serves every request.
import http from "node:http";
const app = http.createServer((req, res) => {
  Promise.resolve().then(() => {
    const junk = [];
    for (let i = 0; i < 3000; i++) junk.push({ i, s: "x".repeat(i % 9) });
    globalThis.__junk = junk;
  });
  res.setHeader("Content-Type", "application/json");
  res.end(JSON.stringify({ ok: true }));
});
app.listen(29501, "127.0.0.1", () => console.log("server ready"));
