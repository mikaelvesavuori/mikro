/*
 * rss-bench bench server — mikro script for the memory-growth harness.
 *
 *   ./build/mikro tools/rss-bench/bench-server.mjs <port> [bare|work] [host]
 *
 *   host defaults to 127.0.0.1; pass 0.0.0.0 to drive it from another
 *   machine on the LAN (e.g. to benchmark a Pi from a workstation).
 *
 * Modes:
 *   bare   GET -> res.end("ok"). The floor: no per-request work beyond
 *          the HTTP tier itself. Use it to separate runtime cost from
 *          app cost.
 *   work   POST JSON -> parse, regex, Buffer roundtrip, JSON response.
 *          A few hundred bytes of allocation churn per request; a proxy
 *          for gateway/API traffic.
 *
 * Every 2s it prints one line to stdout:
 *   [mem] rss=... heapUsed=... heapTotal=... external=... reqs=N
 *
 * This is the in-app half of the measurement; sampler.py is the
 * external OS half. Together they can tell "rooted managed retention"
 * from "allocator/slab retention" from "no growth at all".
 */
import http from "node:http";

const port = Number(process.argv[2]);
const mode = process.argv[3] || "bare";
const host = process.argv[4] || "127.0.0.1";
let reqs = 0;

setInterval(() => {
    const m = process.memoryUsage();
    const mb = (n) => (n / 1048576).toFixed(1);
    console.log(
        `[mem] rss=${mb(m.rss)}MB heapUsed=${mb(m.heapUsed)}MB ` +
        `heapTotal=${mb(m.heapTotal)}MB external=${mb(m.external)}MB reqs=${reqs}`
    );
}, 2000);

const server = http.createServer((req, res) => {
    reqs++;
    if (mode === "work" && req.method === "POST") {
        let body = "";
        req.on("data", (chunk) => { body += chunk; });
        req.on("end", () => {
            let doc = {};
            try { doc = JSON.parse(body || "{}"); } catch { doc = {}; }
            const s = String(doc.s ?? "payload");
            const hit = s.replace(/a/g, "b").length;   /* regex work */
            const buf = Buffer.from(JSON.stringify({ a: 1, b: 2, s }));
            const back = JSON.parse(buf.toString("utf8"));
            res.setHeader("Content-Type", "application/json");
            res.end(JSON.stringify({ ok: true, hit, len: back.s.length, reqs }));
        });
        return;
    }
    res.end("ok");
});

server.listen(port, host, () => {
    console.log(`bench ${mode} listening on ${host}:${port}`);
});
