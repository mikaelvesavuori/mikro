// The MikroEvent demand driver — 's first bundle
// twin. Runs the real esbuild bundle of the mikroevent package
// (vendored verbatim at test/vendor/mikroevent.mjs) through the
// runtime surface its own docs exercise: in-process targets, the
// on/once/off ordering, the emit result contract, the error-handler
// callback, and handleIncomingEvent's process.nextTick lane.
//
// The HTTP-target face (fetch to external urls) stays with the canary
// battery's live-server twins; the https edge policy is the standing
// deviation. Stderr chatter (the package's own console.error rows)
// is not captured — both engines print it identically (probed).
const log = [];
const events = new MikroEvent({ isSilent: true });

events.on("user.created", (d) => log.push("on:" + d.id));
events.once("once.event", () => log.push("once-ran"));
events.addTarget({ name: "internal", events: ["user.created", "once.event"] });

const r1 = await events.emit("user.created", { id: "abc" });
log.push("emit1:" + r1.success + ":" + r1.errors.length);
const r3 = await events.emit("once.event", {});
log.push("emit-once:" + r3.success);
const r4 = await events.emit("once.event", {});
log.push("emit-once-again:" + r4.success);

// off removes the handler
const h = () => log.push("should-not-run");
events.on("x", h);
events.off("x", h);
await events.emit("x", 1);

// target management
log.push("dupe:" + events.addTarget({ name: "internal", events: ["*"] }));
log.push("update:" + events.updateTarget("internal", { events: ["user.created"] }));
log.push("remove:" + events.removeTarget("internal"));
log.push("addEventToTarget:" + (() => {
  const e = new MikroEvent({ isSilent: true });
  e.addTarget({ name: "t", events: ["a"] });
  const both = e.addEventToTarget("t", ["a", "b", "b"]);
  return both;
})());

// a throwing handler feeds the result contract
const events2 = new MikroEvent({
  isSilent: true,
  errorHandler: (e) => log.push("handler:" + e.message)
});
events2.on("boom", () => {
  throw new Error("ka-boom");
});
events2.addTarget({ name: "t", events: ["boom"] });
const r2 = await events2.emit("boom", null);
log.push("emit2:" + r2.success + ":" + r2.errors.length + ":" + r2.errors[0].error.message);

// handleIncomingEvent — the process.nextTick lane (node's law:
// nextTick outranks promise reactions at the drain points)
const events3 = new MikroEvent({ isSilent: true });
events3.on("remote", (d) => log.push("remote:" + d.q));
await events3.handleIncomingEvent(JSON.stringify({ eventName: "remote", data: { q: 42 } }));
/* the emit rides the nextTick lane — wait for it with an explicit
 * barrier (both engines fire the lane before the check phase; the
 * await alone does not order it, and node pins it later
 * than mikro's — an undocumented scheduler difference either way) */
await new Promise((resolve) => setImmediate(resolve));
log.push("after-handle");

// the maxListeners contract (EventEmitter's stored-limit surface)
const e4 = new MikroEvent({ maxListeners: 0, isSilent: true });
e4.on("y", () => {});
log.push("maxListeners-zero-ok");


// ── The HTTP-target face ──
// POST events to the live sink the gate recipe starts (fixture:
// sink-http.mjs). Logs only deterministic verdicts — messages carry
// engine-specific error text and never appear here.
const httpEvents = new MikroEvent({ isSilent: true });
httpEvents.addTarget({ name: "hook", url: "http://127.0.0.1:3047/hook", events: ["hook.event"] });
httpEvents.addTarget({ name: "hookfail", url: "http://127.0.0.1:3047/fail", events: ["hook.fail"] });
httpEvents.addTarget({ name: "dead", url: "http://127.0.0.1:1/dead", events: ["hook.dead"] });
const r5 = await httpEvents.emit("hook.event", { id: "abc123" });
log.push("http-emit:" + r5.success + ":" + r5.errors.length);
const r6 = await httpEvents.emit("hook.fail", { id: "failcase" });
log.push("http-500:" + r6.success + ":" + r6.errors.length);
const r7 = await httpEvents.emit("hook.dead", { id: "refused" });
log.push("http-refused:" + r7.success + ":" + r7.errors.length);

console.log(log.join("\n"));
