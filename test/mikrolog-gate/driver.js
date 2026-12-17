// The mikrolog demand driver — census twin. Runs the real
// esbuild bundle (vendored at test/vendor/mikrolog.mjs) through the
// logging family's core lanes. The census carries three of its
// demands: crypto.randomUUID (the id stamp), process.stdout.write (the
// echo channel — every formatted log row is written through it), and
// node:module's createRequire (the lazy aws-metadata satisfier —
// calling the returned require refuses loudly).
//
// Determinism: the default formatter echoes rows carrying per-run
// timestamps and UUIDs; the driver installs a formatter that projects
// only the timestamp-free fields, so the package's own echo is the
// deterministic transcript — written through process.stdout.write in
// both engines, gating that surface for real. (Patching
// process.stdout.write off is not viable: node's early-ESM console.log
// routes through the property, silencing the whole node side — probed.)
const captured = [];
const transport = { flush: async (logs) => { for (const l of logs) captured.push(l); } };
const logger = new MikroLog();
logger.setTransport(transport);
logger.setFormatter({
  format: (l) =>
    "ECHO " + l.level + " | " + JSON.stringify(l.message) + " | " + l.httpStatusCode +
    " | " + (l.correlationId ?? "-") + " | " + l.error + " | " + JSON.stringify(l.metadata) + "\n",
});

const o1 = logger.info("hello world");
console.log("info:", o1.level, JSON.stringify(o1.message), o1.httpStatusCode);
const o2 = logger.debug("dbg");
console.log("debug:", o2.level, JSON.stringify(o2.message));
const o3 = logger.log("plain", 201);
console.log("log:", o3.level, JSON.stringify(o3.message), o3.httpStatusCode);
console.log("warn-face:", typeof logger.warn);
console.log("error-face:", typeof logger.error);
try {
  const bad = logger.info();
  console.log("nomsg:", bad === undefined ? "undef" : "?");
} catch (e) {
  console.log("nomsg:", e.message.split("\n")[0].slice(0, 60));
}
logger.setCorrelationId("cid-123");
const o4 = logger.info("with correlation");
console.log("corr:", o4.correlationId, o4.level);
logger.enrichNext({ region: "eu-1" });
const o5 = logger.info("enriched");
console.log("enrich:", JSON.stringify({ region: o5.metadata && o5.metadata.region }));
const o6 = logger.info("not enriched");
console.log("unenrich:", JSON.stringify({ region: o6.metadata && o6.metadata.region }));
console.log("keys:", Object.keys(o1).length > 5 ? "sane" : "thin");
console.log("flush-count:", captured.length);
