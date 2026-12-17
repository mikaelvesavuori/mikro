/* — the await-suspension ordering oracle. Every line is tagged
 * so a byte-diff names the first divergence. This file must stay
 * byte-identical to Node 26 (make test diffs test/async-order.expected,
 * generated from node; regenerate only with the oracle itself). */
// against mikro names the first divergence.
const log = (...a) => console.log(...a);

async function basic() {
  await new Promise((r) => setTimeout(r, 5));
  log("basic: resumed");
  return 42;
}
async function catchReject() {
  try {
    await new Promise((_, rej) => setTimeout(() => rej(new Error("boom")), 5));
    log("catchReject: NOT REACHED");
  } catch (e) {
    log("catchReject: caught", e.message);
  }
  return "after-catch";
}
async function seq() {
  log("seq: start");
  await new Promise((r) => setTimeout(r, 5));
  log("seq: one");
  await new Promise((r) => setTimeout(r, 5));
  log("seq: two");
  return "done";
}
async function nested() {
  const v = await basic();
  log("nested: inner", v);
  return v + 1;
}

log("sync: script start");
const p1 = basic();
log("sync: p1 is promise", p1 instanceof Promise);
const p2 = catchReject();
const p3 = seq();
const p4 = nested();
Promise.resolve().then(() => log("micro: then"));
p1.then((v) => log("p1", v));
p2.then((v) => log("p2", v));
p3.then((v) => log("p3", v));
p4.then((v) => log("p4", v));
log("sync: script end");

// post-resume escape: the body's own promise must reject, not crash
async function throwAfter() {
  await new Promise((r) => setTimeout(r, 5));
  throw new Error("post-resume-boom");
}
throwAfter().catch((e) => log("throwAfter:", e.message));
// suspension inside a promise reaction handler
Promise.resolve().then(async () => {
  await new Promise((r) => setTimeout(r, 5));
  log("thenAsync: resumed");
  return "then-async-value";
}).then((v) => log("thenAsync value:", v));
// three suspensions in one body
(async () => {
  const a = await new Promise((r) => setTimeout(() => r(1), 5));
  await new Promise((r) => setTimeout(() => r(2), 5));
  await new Promise((r) => setTimeout(() => r(3), 5));
  log("triple:", a + 6);
})();
