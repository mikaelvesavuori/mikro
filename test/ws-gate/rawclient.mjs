// The ws-gate raw codec client — hand-rolled RFC 6455 frames over a
// raw TCP socket, mikro-only (the node reference fixture is a lenient
// peer; these rows pin the strict wire law: mask enforcement, UTF-8
// validation, fragmentation reassembly, the close handshake).
// Usage: node test/ws-gate/rawclient.mjs port
import net from "node:net";

const port = Number(process.argv[2]);
const KEY = "dGhlIHNhbXBsZSBub25jZQ==";

const handshake = (path, headers) => new Promise((resolve, reject) => {
  const sock = net.connect(port, "127.0.0.1", () => {
    sock.write(
      "GET " + path + " HTTP/1.1\r\n" +
      "host: 127.0.0.1:" + port + "\r\n" +
      "connection: upgrade\r\n" +
      "upgrade: websocket\r\n" +
      (headers || "sec-websocket-key: " + KEY + "\r\nsec-websocket-version: 13") +
      "\r\n\r\n");
  });
  let head = Buffer.alloc(0);
  const onData = (d) => {
    head = Buffer.concat([head, d]);
    const idx = head.indexOf("\r\n\r\n");
    if (idx >= 0) {
      sock.removeListener("data", onData);
      resolve({ sock, head: head.subarray(0, idx + 4).toString("utf8"),
                rest: head.subarray(idx + 4) });
    }
  };
  sock.on("data", onData);
  sock.on("error", reject);
  setTimeout(() => reject(new Error("handshake timeout")), 2000).unref();
});

/* read exactly n bytes from rest+socket */
const makeReader = (sock, rest) => {
  let buf = Buffer.from(rest);
  const waiters = [];
  sock.on("data", (d) => { buf = Buffer.concat([buf, d]); pump(); });
  let pump = () => {};
  const take = (n) => new Promise((resolve) => {
    const step = () => {
      if (buf.length >= n) { const out = buf.subarray(0, n); buf = buf.subarray(n); resolve(out); return true; }
      return false;
    };
    if (step()) return;
    waiters.push(step);
  });
  pump = () => { for (let i = waiters.length - 1; i >= 0; i--) { if (waiters[i]()) waiters.splice(i, 1); } };
  return take;
};

const readFrame = async (take) => {
  const b0 = (await take(1))[0];
  const b1 = (await take(1))[0];
  const op = b0 & 0x0f;
  let len = b1 & 0x7f;
  if (len === 126) len = (await take(2)).readUInt16BE(0);
  else if (len === 127) len = Number((await take(8)).readBigUInt64BE(0));
  const payload = await take(len);
  return { fin: !!(b0 & 0x80), op, payload };
};

const maskedFrame = (fin, op, payload) => {
  const mask = Buffer.from([0x12, 0x34, 0x56, 0x78]);
  const b0 = (fin ? 0x80 : 0) | op;
  const p = Buffer.from(payload);
  let hdr;
  if (p.length < 126) hdr = Buffer.from([b0, 0x80 | p.length]);
  else if (p.length <= 0xffff) {
    hdr = Buffer.alloc(4);
    hdr[0] = b0; hdr[1] = 0x80 | 126; hdr.writeUInt16BE(p.length, 2);
  } else {
    hdr = Buffer.alloc(10);
    hdr[0] = b0; hdr[1] = 0x80 | 127; hdr.writeBigUInt64BE(BigInt(p.length), 2);
  }
  const masked = Buffer.alloc(p.length);
  for (let i = 0; i < p.length; i++) masked[i] = p[i] ^ mask[i % 4];
  return Buffer.concat([hdr, mask, masked]);
};

const unmaskedFrame = (fin, op, payload) => {
  const p = Buffer.from(payload);
  const b0 = (fin ? 0x80 : 0) | op;
  return Buffer.concat([Buffer.from([b0, p.length]), p]);
};

const results = [];
const row = (k, v) => results.push(k + ": " + v);

/* unmasked client frame → close 1002 */
{
  const { sock, rest } = await handshake("/", null);
  const take = makeReader(sock, rest);
  sock.write(unmaskedFrame(true, 0x1, "hi"));
  const f = await readFrame(take);
  row("unmasked", f.op === 0x8 ? f.payload.readUInt16BE(0) : "no-close");
  sock.destroy();
}

/* fragmented text → reassembled echo */
{
  const { sock, rest } = await handshake("/f", null);
  const take = makeReader(sock, rest);
  sock.write(maskedFrame(false, 0x1, "frag:"));
  sock.write(maskedFrame(true, 0x0, "mented"));
  const f = await readFrame(take);
  row("frag", f.op === 0x1 ? f.payload.toString("utf8") : "op-" + f.op);
  sock.destroy();
}

/* invalid UTF-8 text → close 1007 */
{
  const { sock, rest } = await handshake("/u", null);
  const take = makeReader(sock, rest);
  sock.write(maskedFrame(true, 0x1, Buffer.from([0xff, 0xfe])));
  const f = await readFrame(take);
  row("utf8", f.op === 0x8 ? f.payload.readUInt16BE(0) : "no-close");
  sock.destroy();
}

/* masked ping → auto pong with the echoed payload */
{
  const { sock, rest } = await handshake("/p", null);
  const take = makeReader(sock, rest);
  sock.write(maskedFrame(true, 0x9, "yo"));
  const f = await readFrame(take);
  row("pong", f.op === 0xA ? f.payload.toString("utf8") : "op-" + f.op);
  sock.destroy();
}

/* close 1000 → echoed close 1000 */
{
  const { sock, rest } = await handshake("/c", null);
  const take = makeReader(sock, rest);
  sock.write(maskedFrame(true, 0x8, Buffer.from([0x03, 0xe8])));
  const f = await readFrame(take);
  row("close", f.op === 0x8 ? f.payload.readUInt16BE(0) : "op-" + f.op);
  sock.destroy();
}

/* sec-websocket-version 12 → 426 + Sec-WebSocket-Version: 13 */
{
  const { head, sock } = await handshake("/v", "sec-websocket-key: " + KEY + "\r\nsec-websocket-version: 12");
  row("version", head.includes("426") && head.includes("Sec-WebSocket-Version: 13") ? "426" : "other");
  sock.destroy();
}

/* garbage key → 400 */
{
  const { head, sock } = await handshake("/k", "sec-websocket-key: !!!!\r\nsec-websocket-version: 13");
  row("badkey", head.includes("400") ? "400" : "other");
  sock.destroy();
}

for (const line of results) console.log(line);
process.exit(0);
