// request-input-max-gate fixture — Mikro's HTTP server answers 200 OK;
// the gate pins that an oversize Content-Length gets 413 before the
// handler (or any body byte) is seen, and a small request passes through.
import http from "node:http";

const server = http.createServer((req, res) => {
  res.statusCode = 200;
  res.setHeader("Content-Type", "text/plain");
  res.end("ok");
});

server.listen(3023, "127.0.0.1", () => {
  console.log("request-input-max fixture ready");
});
