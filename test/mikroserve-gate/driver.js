// mikroserve gate — appended to the vendored mikroserve.mjs (its export
// block is stripped). Boots the real MikroServe bundle under mikro on a
// fixed port, rate limiting disabled so responses are fully deterministic;
// the Makefile curls the routes below and byte-diffs the transcripts.
const app = new MikroServe({
  port: 29498,
  host: "127.0.0.1",
  debug: false,
  rateLimit: { enabled: false, requestsPerMinute: 100 }
});
app.get("/hello", (c) => c.json({ ok: true, who: "mikro" }));
app.get("/echo/:name", (c) => c.json({ echo: c.params.name, q: c.query }));
app.post("/echo-body", (c) => c.json({ got: c.body }));
app.start();
