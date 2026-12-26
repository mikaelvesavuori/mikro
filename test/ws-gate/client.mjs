// The ws-gate client — node's stable global WebSocket (undici), the
// oracle. Runs against both servers (node fixture on 3035, mikro
// native tier on 3036); transcripts must be byte-identical.
const url = process.argv[2];
const t = (k, v) => console.log(k + ": " + v);

const ws = new WebSocket(url);
ws.binaryType = "arraybuffer";
ws.onopen = () => {
  t("open", "ok");
  ws.send("hello");
  ws.send(new Uint8Array([0xde, 0xad, 0xbe, 0xef]));
  ws.send("ping-me");
  setTimeout(() => ws.send("close-me"), 150);
};
ws.onmessage = (e) => {
  if (typeof e.data === "string") t("msg", e.data);
  else t("msg", "bin:" + Buffer.from(e.data).toString("hex"));
};
ws.onclose = (e) => { t("close", e.code + " " + JSON.stringify(e.reason)); process.exit(0); };
/* the watchdog covers a stalled handshake/close */
setTimeout(() => { console.log("TIMEOUT"); process.exit(1); }, 2000);
