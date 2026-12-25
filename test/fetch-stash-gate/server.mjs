// mikro-only server for the fetch-stash gate — pinned responses on 29497.
import http from "node:http";
const app = http.createServer((req, res) => {
  if (req.url === "/cl") {
    res.setHeader("Content-Type", "text/plain");
    res.setHeader("Content-Length", "13");
    res.end("plain-cl-body");
  } else if (req.url === "/json") {
    res.setHeader("Content-Type", "application/json");
    res.end('{"late":"json"}');
  } else if (req.url === "/utf8") {
    res.setHeader("Content-Type", "text/plain");
    res.end("héllo wörld ✓");
  } else if (req.url === "/empty") {
    res.setHeader("Content-Length", "0");
    res.end();
  } else {
    res.setHeader("Content-Type", "text/plain");
    res.end("ok");
  }
});
app.listen(29497, "127.0.0.1", () => console.log("server ready"));
