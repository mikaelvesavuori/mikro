// The body-gate sink — / : a stream-shaped HTTP server.
// The first candidate fetch responses were/are synchronous: the head
// arrives early, the body late — exercises of the exchange
// done everything else on arrival.
import http from "node:http";

http.createServer((req, res) => {
  if (req.url === "/stream") {
    res.writeHead(200, { "content-type": "text/plain", "x-mark": "bodygate" });
    setTimeout(() => res.write("c1:late "), 30);
    setTimeout(() => res.write("c2:later "), 60);
    setTimeout(() => res.end("c3:last"), 90);
  } else if (req.url === "/cl") {
    res.setHeader("content-type", "text/plain");
    setTimeout(() => res.end("plain-cl-body"), 30);
  } else if (req.url === "/json") {
    setTimeout(() => res.writeHead(200, { "content-type": "application/json" }), 20);
    setTimeout(() => res.end('{"late":"json"}'), 40);
  } else if (req.url === "/redir") {
    res.writeHead(301, { location: "/cl" });
    res.end(); /* in node a writeHead-without-end holds the keep-alive
                  connection forever — undici's follow request queued
                  behind it and timed out; the   shape biting the
                  hand that pinned it */
  } else {
    res.writeHead(404, { "content-type": "text/plain" });
    res.end("nope");
  }
}).listen(3012, "127.0.0.1", () => console.log("body sink ready"));
