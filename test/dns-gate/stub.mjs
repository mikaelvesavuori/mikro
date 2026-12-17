// dns-gate stub — a loopback UDP DNS responder for the resolveMx twin.
// Answers MX queries deterministically; anything else is NXDOMAIN. Both
// engines point here: node via dns.setServers(['127.0.0.1:39489']),
// mikro via MIKRO_DNS_SERVER=127.0.0.1:39489. Port is gate-owned.
import dgram from "node:dgram";

const MX_ANS = {
  "mail.example.test": [
    { pref: 10, exchange: "mx1.example.test." },
    { pref: 20, exchange: "mx2.example.test." },
  ],
};
const FLAGS = { nxdomain: 0x8183, servfail: 0x8182, refused: 0x8185 };
const NOERROR_TC = 0x8100 | 0x0200; // qr|rd + TC (mikro: truncated)

const labelBuf = (name) => {
  const parts = name.split(".").filter(Boolean);
  const out = [];
  for (const p of parts) {
    out.push(p.length);
    for (let i = 0; i < p.length; i++) out.push(p.charCodeAt(i));
  }
  out.push(0);
  return Buffer.from(out);
};
const qnameLen = (name) => labelBuf(name).length;

const srv = dgram.createSocket("udp4");
srv.on("message", (msg, rinfo) => {
  if (process.env.DNS_GATE_DEBUG) console.error("query:", msg.toString("hex"));
  if (msg.length < 12) return; // not a query — drop
  const id = msg.readUInt16BE(0);
  const flags = msg.readUInt16BE(2);
  if (flags & 0x8000) return; // not a query — drop
  const arcount = msg.readUInt16BE(10); // client MAY advertise EDNS (opt); RFC 6891: answer with one too
  const optRR = Buffer.from([0x00, 0x00, 0x29, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00]); // owner root, type opt(41), class 4096, ttl 0, rdlen 0
  // parse the question qname
  let off = 12;
  const labels = [];
  for (;;) {
    const len = msg[off];
    if (len === 0) { off += 1; break; }
    labels.push(msg.toString("utf8", off + 1, off + 1 + len));
    off += 1 + len;
  }
  const qname = labels.join(".").toLowerCase();
  const qtype = msg.readUInt16BE(off);
  const qclass = msg.readUInt16BE(off + 2);
  const question = msg.subarray(12, off + 4);

  const reply = (rcode, answers) => {
    const header = Buffer.alloc(12);
    header.writeUInt16BE(id, 0);
    header.writeUInt16BE(0x8000 | 0x0100 | 0x0080 | rcode, 2); // qr rd RA
    header.writeUInt16BE(1, 4);
    header.writeUInt16BE(answers.length, 6);
    header.writeUInt16BE(0, 8);
    header.writeUInt16BE(arcount ? 1 : 0, 10);
    const body = [header, question];
    for (const a of answers) {
      const ex = labelBuf(a.exchange);
      const rec = Buffer.alloc(14 + ex.length); // owner ptr(2) type(2) class(2) ttl(4) rdlen(2) pref(2) + exchange
      rec.writeUInt16BE(0xc00c, 0); // owner = pointer to the question's qname
      rec.writeUInt16BE(15, 2); // MX
      rec.writeUInt16BE(1, 4); // in
      rec.writeUInt32BE(300, 6); // ttl
      rec.writeUInt16BE(2 + ex.length, 10);
      rec.writeUInt16BE(a.pref, 12);
      ex.copy(rec, 14);
      body.push(rec);
    }
    if (arcount) body.push(optRR);
    srv.send(Buffer.concat(body), rinfo.port, rinfo.address);
  };

  if (qtype !== 15 || qclass !== 1) return reply(3, []); // only MX/in modeled
  if (qname === "empty.example.test") return reply(0, []); // NOERROR, ancount=0 (ENODATA)
  if (qname === "nx.example.test") return reply(3, []);    // NXDOMAIN
  if (qname === "servfail.example.test") return reply(2, []); // SERVFAIL
  if (qname === "refused.example.test") return reply(5, []);  // REFUSED
  if (qname === "truncated.example.test") {
    const header = Buffer.alloc(12);
    header.writeUInt16BE(id, 0);
    header.writeUInt16BE(NOERROR_TC, 2);
    header.writeUInt16BE(1, 4);
    header.writeUInt16BE(0, 6);
    header.writeUInt16BE(0, 8);
    header.writeUInt16BE(arcount ? 1 : 0, 10);
    const body = [header, question];
    if (arcount) body.push(optRR);
    return srv.send(Buffer.concat(body), rinfo.port, rinfo.address);
  }
  const answers = MX_ANS[qname];
  if (answers) return reply(0, answers);
  return reply(3, []); // unknown name — NXDOMAIN
});
srv.on("listening", () => console.log("stub ready"));
srv.bind(39489, "127.0.0.1");
