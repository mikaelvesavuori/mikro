// The net-gate native arm (mikro-only pins, run with the sink up):
// the out-of-profile divergences and profile faces a twin cannot carry.
// — the dial law : names belong to the edge tier
// — write-after-end: mikro throws sync where node emits the async
// ERR_STREAM_WRITE_AFTER_END event — out-of-profile, message identical
// — the second end() no-ops instead of throwing
import net from "node:net";

const t = (k, v) => console.log(k + ": " + v);

// 1. the dial law
try {
  net.createConnection({ host: "example.com", port: 443 });
  t("dns-dial", "CONNECTED?!");
} catch (e) {
  t("dns-dial", e.name + " " + e.message.slice(0, 48));
}

// 2. port range (node's own message law)
try {
  net.createConnection({ host: "127.0.0.1", port: 70000 });
  t("port-range", "CONNECTED?!");
} catch (e) {
  t("port-range", e.name + " " + e.message.slice(0, 52));
}

// 3. path/pipe dials refuse (the pipe tier is out-of-profile out)
try {
  net.createConnection({ path: "/tmp/sock" });
  t("path-dial", "CONNECTED?!");
} catch (e) {
  t("path-dial", e.name + " " + e.message.slice(0, 40));
}

// 4. write-after-end (sync throw — the out-of-profile divergence) + 2nd-end no-op.
// No BYE: the sink must not fin us (the default auto-close law would
// destroy the conn and the row would pin the wrong message) — a plain
// end() keeps the connection alive with our fin out, reads still open.
const s = net.createConnection({ host: "127.0.0.1", port: 3007 });
await new Promise((r) => s.once("connect", r));
s.end();
try {
  s.write("x");
  t("write-after-end", "WROTE?!");
} catch (e) {
  t("write-after-end", e.name + " " + e.message.slice(0, 24));
}
const secondEnd = s.end();
t("second-end", secondEnd === s ? "this" : String(secondEnd));
s.destroy();
const closedS = new Promise((r) => s.once("close", r));
t("refuse-arm-done", ".");
