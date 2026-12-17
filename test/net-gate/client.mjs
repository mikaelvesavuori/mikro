// The net-gate twin arm — the same driver under node and mikro against
// the same sink (proof consumer: node:net client sockets).
// Rows are await-sequenced, so emission chronology never reaches the
// transcript. What is pinned: connect, string + Buffer round-trips,
// the utf8 split-codepoint hold-back law, refused-connection error
// events, allowHalfOpen, and node's default close law (allowHalfOpen
// false auto-ends the writable side on the peer's fin).
// mikro-only faces (the dial law, write-after-end) live in
// native-refuse.mjs — out-of-profile divergences never ride a twin.
import net from "node:net";

const t = (k, v) => console.log(k + ": " + v);

// — connect + string round-trips —
const sock = net.createConnection({ host: "127.0.0.1", port: 3007 });
sock.setEncoding("utf8");
const once = (s, ev) => new Promise((r) => s.once(ev, r));
/* collect until the line's newline — TCP segmentation and event
 * scheduling must never reach the transcript (a bare once("data")
 * races the wire; the decoded stream is the law) */
const reply = (s) => new Promise((r) => {
  let acc = "";
  s.on("data", (d) => {
    acc += d;
    if (acc.includes("\n")) { s.removeAllListeners("data"); r(acc); }
  });
});
await once(sock, "connect");
t("connected", "yes");
sock.write("hello\n");
t("r1", (await reply(sock)).trim());
sock.write("substrate-check\n");
t("r2", (await reply(sock)).trim());

// — Buffer payload, Buffer reply (default encoding) —
const s2 = net.createConnection(3007, "127.0.0.1");
await once(s2, "connect");
const bufReply = await (async () => {
  const p = new Promise((r) => s2.once("data", r));
  s2.write(Buffer.from("buffer world\n"));
  return p;
})();
t("buf", bufReply.toString("utf8").trim(), "len-" + bufReply.length);

// — the utf8 hold-back law: a 2-byte char split across writes —
const s3 = net.createConnection({ port: 3007, host: "127.0.0.1" });
s3.setEncoding("utf8");
await once(s3, "connect");
const p4 = new Promise((r) => {
  let acc = "";
  s3.on("data", (d) => {
    acc += d;
    if (acc.includes("\n")) { s3.removeAllListeners("data"); r(acc); }
  });
});
/* the sink writes [0xc3] then [0xa9, '\n'] back-to-back, nothing
 * injected: however TCP segments them, the decoded stream is é
 */
s3.write("SPLIT\n");
const got4 = (await p4).trim();
t("utf8-split", JSON.stringify(got4), got4.charCodeAt(0).toString(16));

// — refused connection, error caught —
const refused = net.createConnection({ host: "127.0.0.1", port: 3099 });
const errP = new Promise((r) => refused.once("error", (e) => r(e)));
const e5 = await errP;
t("refused-caught", e5.code);
refused.destroy();

// — allowHalfOpen — the peer fin does not auto-close us —
const aho = net.createConnection({ host: "127.0.0.1", port: 3007, allowHalfOpen: true });
aho.setEncoding("utf8");
await once(aho, "connect");
aho.write("half\n");
t("aho-reply", (await reply(aho)).trim());
const ahoEnd = new Promise((r) => aho.once("end", r));
const ahoClose = new Promise((r) => aho.once("close", r));
aho.write("BYE\n");
await new Promise((r) => aho.once("data", r)); // "server-end"
await ahoEnd;
t("aho-end", "yes");
aho.end(); // our fin now
const ch = await ahoClose;
t("aho-close", String(ch));

// — node's default: peer fin auto-ends, close fires alone —
const fin = new Promise((r) => sock.once("end", r));
const closed = new Promise((r) => sock.once("close", r));
sock.write("BYE\n");
await new Promise((r) => sock.once("data", r)); // "server-end"
await fin;
t("end-event", "yes");
const hc = await closed;
t("close-event", String(hc));

s2.destroy();
s3.destroy();
t("done", ".");
