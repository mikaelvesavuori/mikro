// The SSE-gate sink — a server-sent-events endpoint whose second
// response differs only if the Last-Event-id header round-trips (the
// gate pins the reconnect contract from the client side; the sink's
// log is not part of the twin diff).
import http from "node:http";

http.createServer((req, res) => {
  const lei = req.headers["last-event-id"] || "none";
  res.writeHead(200, { "content-type": "text/event-stream", "connection": "keep-alive" });
  if (lei === "42") {
    res.write("data: resumed-42\n\n");
  } else {
    res.write("retry: 60\nid: 42\ndata: first\n\n");
  }
  setTimeout(() => res.end(), 30);
}).listen(3024, "127.0.0.1", () => console.log("sse sink ready"));
