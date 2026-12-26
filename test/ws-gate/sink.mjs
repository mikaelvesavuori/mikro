// The ws-gate mikro sink — the native WS tier behind mikro's
// node:http upgrade path. Behavior must mirror sink-node.mjs
// byte-for-byte at the transcript level (the gate diffs).
import http from "node:http";

const srv = http.createServer((req, res) => res.end("http"));
srv.on("upgrade", (req, ws) => {
  ws.on("message", (data, isBinary) => {
    if (isBinary) {
      console.log("server msg: binary " + data.length);
      ws.send(data, { binary: true });
      return;
    }
    const s = data;
    if (s === "ping-me") { ws.ping("pp"); console.log("server: pinged"); return; }
    if (s === "close-me") { ws.close(1000, "done"); return; }
    console.log("server msg: text " + s);
    ws.send("echo:" + s);
  });
  ws.on("pong", (p) => console.log("server: saw pong " + p.length));
  ws.on("close", (code, reason) => console.log("server close: " + code + " " + reason));
});
srv.listen(3036, "127.0.0.1", () => console.log("ws sink ready"));
