// The mikroevent-gate live sink — the fixture HTTP endpoint the
// HTTP-target face POSTs events to. The 200 row and the 500 row both
// log one line (method, path, content-type, body); the 404 is a
// static miss. Transcripts diff byte-identically across engines.
import http from "node:http";

http.createServer((req, res) => {
  let body = "";
  req.on("data", (c) => { body += c; });
  req.on("end", () => {
    if (req.url === "/hook" && req.method === "POST") {
      console.log("sink: POST /hook ct=" + (req.headers["content-type"] || "none") + " body=" + body);
      res.writeHead(200, { "content-type": "application/json" });
      res.end("{\"ok\":true}");
      return;
    }
    if (req.url === "/fail" && req.method === "POST") {
      console.log("sink: POST /fail ct=" + (req.headers["content-type"] || "none") + " body=" + body);
      res.writeHead(500, { "content-type": "text/plain" });
      res.end("nope");
      return;
    }
    res.writeHead(404, { "content-type": "text/plain" });
    res.end("nope");
  });
}).listen(3047, "127.0.0.1", () => console.log("mikroevent sink ready"));
