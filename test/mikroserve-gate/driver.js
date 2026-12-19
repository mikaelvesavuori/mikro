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
// — the streamed-response reference (the mikroserve-upstream handoff) —
// c.raw() bypasses the descriptor adapter; { _handled: true } tells the
// app layer to skip respond() (the same hook a future MikroServe
// binaryStream descriptor will use). Content flows through the live
// path: the first write engages chunked framing at handler return, the
// pump lands one frame per write on loop turns. Both lanes run this
// exact code. Neither lane sets Content-Length (mikro forbids CL with
// progressive writes by design) — chunked + Connection: close on both,
// the no-resume law for live responses.
const STREAM_FIXTURE = process.cwd() + "/test/mikroserve-gate/fixture-stream.txt";
// the shipped helper (mikroserve >= 1.3.0) — same fixture, same bytes on
// the wire; the reference route above stays as the multi-frame probe
app.get("/stream-file", (c) =>
  c.binaryStream(STREAM_FIXTURE, "text/plain; charset=utf-8")
);
app.get("/stream", (c) => {
  const res = c.raw();
  const size = fsRef.statSync(STREAM_FIXTURE).size;
  const fd = fsRef.openSync(STREAM_FIXTURE, "r");
  res.writeHead(200, {
    "Content-Type": "text/plain; charset=utf-8",
    "Connection": "close"
  });
  const CHUNK = 512;
  let offset = 0;
  const readChunk = () => {
    const len = Math.min(CHUNK, size - offset);
    const buf = Buffer.alloc(len);
    const n = fsRef.readSync(fd, buf, 0, len, offset);
    offset += n;
    return buf;
  };
  res.write(readChunk());
  if (offset < size) {
    const pump = () => {
      res.write(readChunk());
      if (offset < size) setTimeout(pump, 0);
      else { fsRef.closeSync(fd); res.end(); }
    };
    setTimeout(pump, 0);
  } else { fsRef.closeSync(fd); res.end(); }
  return { _handled: true };
});
app.start();
