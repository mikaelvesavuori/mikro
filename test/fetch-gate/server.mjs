// mikro server for the fetch gate — serves pinned responses on 39499.
import http from "node:http";
const app = http.createServer((req, res) => {
  const chunks = [];
  req.on("data", (c) => chunks.push(c));
  req.on("end", () => {
    const body = Buffer.concat(chunks);
    if (req.url === "/json") {
      res.setHeader("Content-Type", "application/json");
      res.end(JSON.stringify({ hello: "world" }));
    } else if (req.url === "/echo") {
      res.setHeader("Content-Type", req.headers["content-type"] || "application/octet-stream");
      res.end(body);
    } else if (req.url === "/status/418") {
      res.statusCode = 418;
      res.end("teapot");
    } else if (req.url === "/redirect") {
      res.statusCode = 302;
      res.setHeader("Location", "/json");
      res.end();
    } else if (req.url === "/headers") {
      res.setHeader("X-Test-Header", "mikro-ok");
      res.end("headers");
    } else if (req.url === "/wr") {
      /* write-before-end — the chunked wire rule */
      res.write("he");
      res.write("llo");
      res.end();
    } else if (req.url === "/user-cl") {
      res.setHeader("Content-Length", "5");
      res.write("he");
      res.write("llo");
      res.end();
    } else if (req.url === "/sse") {
      /* the SSE shape: event frames written progressively, closed at
       * end — the client's de-chunked view is the byte-pinned row */
      res.setHeader("Content-Type", "text/event-stream");
      res.write("data: one\n\n");
      res.write("data: two\n\n");
      res.write("id: 7\ndata: three\n\n");
      res.end();
    } else {
      res.statusCode = 404;
      res.end("nope");
    }
  });
});
app.listen(39499, "127.0.0.1", () => console.log("server ready"));
