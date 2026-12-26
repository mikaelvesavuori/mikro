// The ws-gate reference server — plain RFC 6455 in node, hand-rolled,
// for the twin against mikro's native tier (same behavior, same wire,
// both against the node WebSocket client). Deliberately dependency-free.
import http from "node:http";
import crypto from "node:crypto";

const GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
const srv = http.createServer((req, res) => res.end("http"));
srv.on("upgrade", (req, socket) => {
  const key = req.headers["sec-websocket-key"];
  const accept = crypto.createHash("sha1").update(key + GUID).digest("base64");
  socket.write(
    "HTTP/1.1 101 Switching Protocols\r\n" +
    "Upgrade: websocket\r\n" +
    "Connection: Upgrade\r\n" +
    "Sec-WebSocket-Accept: " + accept + "\r\n\r\n");
  let buf = Buffer.alloc(0);
  const frame = (opcode, p) => {
    socket.write(Buffer.concat([Buffer.from([0x80 | opcode, p.length]), p]));
  };
  socket.on("data", (d) => {
    buf = Buffer.concat([buf, d]);
    for (;;) {
      if (buf.length < 2) break;
      const op = buf[0] & 0x0f;
      const masked = !!(buf[1] & 0x80);
      let len = buf[1] & 0x7f, off = 2;
      if (len === 126) { if (buf.length < 4) break; len = buf.readUInt16BE(2); off = 4; }
      else if (len === 127) { if (buf.length < 10) break; len = Number(buf.readBigUInt64BE(2)); off = 10; }
      const maskOff = off;
      if (masked) off += 4;
      if (buf.length < off + len) break;
      let payload = Buffer.from(buf.subarray(off, off + len));
      if (masked) {
        const mask = buf.subarray(maskOff, maskOff + 4);
        for (let i = 0; i < payload.length; i++) payload[i] ^= mask[i % 4];
      }
      buf = buf.subarray(off + len);
      if (op === 0x1) {
        const s = payload.toString("utf8");
        if (s === "ping-me") { frame(0x9, Buffer.from("pp")); console.log("server: pinged"); return; }
        if (s === "close-me") {
          const rs = Buffer.from("done");
          frame(0x8, Buffer.concat([Buffer.from([0x03, 0xe8]), rs]));
          return;
        }
        console.log("server msg: text " + s);
        frame(0x1, Buffer.from("echo:" + s));
      } else if (op === 0x2) {
        console.log("server msg: binary " + payload.length);
        frame(0x2, payload);
      } else if (op === 0x8) {
        const code = payload.length >= 2 ? payload.readUInt16BE(0) : 1000;
        const reason = payload.length >= 2 ? payload.subarray(2).toString() : "";
        console.log("server close: " + code + " " + reason);
        frame(0x8, Buffer.concat([Buffer.from([0x03, 0xe8])]));
        socket.end();
      } else if (op === 0xA) {
        console.log("server: saw pong " + payload.length);
      }
    }
  });
});
srv.listen(3035, "127.0.0.1", () => console.log("ws sink ready"));
