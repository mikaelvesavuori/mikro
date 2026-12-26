// The sidecar-gate sink — / . This node process is
// the oracle side of the lane: it impersonates the TLS forwarder's
// plaintext backend, echoing back exactly the engine-relevant request
// facts (Host header, method, path, the driver's x-original-host,
// body length) so the two engines' rides can be byte-diffed without
// pinning engine-specific defaults like User-Agent.
import http from "node:http";

const srv = http.createServer((req, res) => {
  const chunks = [];
  req.on("data", (c) => chunks.push(c));
  req.on("end", () => {
    if (req.url === "/hop") {
      // the lane's hardest law: an https Location in a follow chain —
      // rides only when the map covers it (native arm pin)
      res.writeHead(302, { location: "https://mapped.test/echo2?r=1" });
      return res.end();
    }
    if (req.url === "/hoplint") {
      // relative hop: stays on the sink — safe for the node twin arm
      res.writeHead(302, { location: "/echo2" });
      return res.end();
    }
    const body = JSON.stringify({
      host: req.headers.host || "",
      method: req.method,
      url: req.url,
      xtunnel: req.headers["x-original-host"] || "",
      blen: Buffer.concat(chunks).length,
    });
    res.writeHead(200, { "content-type": "application/json" });
    res.end(body);
  });
});
srv.listen(3006, "127.0.0.1", () => console.log("sink ready"));
