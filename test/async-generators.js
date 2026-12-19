/* async iteration — the queue-driven tier. An
 * async generator body rides the same suspension as an async function
 * (isAsync + isGenerator together); its awaits park the multi-frame
 * capture on promise reactions and its yields settle the request
 * queue's head promise. Requests (next/return/throw) queue FIFO — each
 * steps the body once; resolutions flow through the wrap chain so
 * consumers run a microtask later (node's AsyncGeneratorResolve queue
 * law); throw() lands in the body's own try/catch and an uncaught
 * throw rejects the head request (the m_throw async conversion, keyed
 * on the frame's asyncPromise = the request promise — the free law).
 * for await...of drives any @@asyncIterator carrier (the async faces
 * included) and falls back to the sync carriage when absent. The one
 * out-of-profile cut: yield-star inside an async generator refuses loudly.
 * Byte-diffed against the Node 26 oracle. */

// 1. the sequence: promise results FIFO, return value rides done
async function* ag1() { yield 1; yield 2; return 3; }
{
  const it = ag1();
  const all = [];
  it.next().then((r) => all.push("n1:" + JSON.stringify(r)));
  it.next().then((r) => all.push("n2:" + JSON.stringify(r)));
  Promise.resolve().then(() => console.log("drain-partial:", all.length));
  setTimeout(() => {
    console.log("order:", all.join(" | "));
    it.next().then((r) => console.log("ret-done:", JSON.stringify(r)));
  }, 2);
}

// 2. await inside the body delays the pending request
async function* ag2() { const v = await Promise.resolve("pv"); yield v; }
setTimeout(() => {
  ag2().next().then((r) => console.log("await-body:", JSON.stringify(r)));
}, 30);

// 3. the FIFO queue: three queued next()s step the body thrice, in order
async function* ag3() { yield "a"; yield "b"; yield "c"; }
setTimeout(() => {
  const it = ag3();
  const rows = [];
  const done = (n, v) => { rows.push(n + ":" + v); if (rows.length === 3) console.log("fifo:", rows.join(",")); };
  it.next().then((r) => done("1", r.value));
  it.next().then((r) => done("2", r.value));
  it.next().then((r) => done("3", r.value));
}, 60);

// 4. values inject through next(v)
async function* ag4() { const a = yield 1; yield "got:" + a; }
setTimeout(() => {
  const it = ag4();
  it.next().then(() => {});
  it.next(42).then((r) => console.log("inject:", r.value));
}, 90);

// 5. throw(): the body catches at the yield; uncaught rejects the request
async function* ag5() { try { yield 1; } catch (e) { yield "caught:" + e; } }
setTimeout(() => {
  const it = ag5();
  it.next().then(() => {});
  it.throw("zap").then((r) => console.log("ag-throw:", r.value));
}, 120);
async function* ag6() { yield 1; }
setTimeout(() => {
  const it = ag6();
  it.next().then(() => {});
  it.throw(new TypeError("boom"))
    .catch((e) => console.log("ag-throw-uncaught:", e.constructor.name + ":" + e.message));
}, 150);

// 6. return(): the finally runs, the arg rides done, post-done drains FIFO
async function* ag7() { try { yield 1; } finally { console.log("ag7-fin"); } }
setTimeout(() => {
  const it = ag7();
  it.next().then(() => {});
  it.return("stop").then((r) => console.log("ag-return:", JSON.stringify(r)));
}, 180);
async function* ag8() { yield 1; }
setTimeout(() => {
  const it = ag8();
  it.next().then(() => {});
  it.next().then((r) => console.log("post-done:", JSON.stringify(r)));
  it.next("chaff").then((r) => console.log("post-chaff:", JSON.stringify(r)));
  it.return("late").then((r) => console.log("post-ret:", JSON.stringify(r)));
  it.throw(new Error("late2")).catch((e) => console.log("post-throw:", e.message));
}, 210);

// 7. identity surface: self, tag, the console marker, empty own names
setTimeout(() => {
  async function* agx() { yield 1; }
  const g = agx();
  console.log("self:", g[Symbol.asyncIterator]() === g ? "self" : "split");
  console.log("tag:", String(g));
  console.log("console:", g);
  console.log("own:", JSON.stringify(Object.getOwnPropertyNames(g)));
}, 240);

// 8. for await over an async generator — and a queued next() draining mid-loop
setTimeout(async () => {
  async function* src() { yield 10; yield 20; }
  const got = [];
  for await (const v of src()) { got.push(v); }
  console.log("forawait:", got.join(","));
}, 270);

// 9. for await over a sync carrier (the spec's fallback carriage)
setTimeout(async () => {
  const got = [];
  for await (const v of ["x", "y"]) { got.push(v); }
  console.log("sync-carriage:", got.join(","));
}, 300);

// 10. break closes the async generator (its return() runs); completion never
setTimeout(async () => {
  let closed = 0;
  async function* src2() { try { yield 1; yield 2; } finally { closed++; } }
  for await (const v of src2()) { if (v === 1) break; }
  console.log("break-close:", closed);
  for await (const v of src2()) {}
  console.log("complete-close:", closed);
}, 330);

// 11. methods everywhere: object literal, class instance + static
setTimeout(() => {
  const o = { async *m() { yield "om"; } };
  class C { async *im() { yield "cim"; } static async *sm() { yield "csm"; } }
  const rows = [];
  const done = (v) => { rows.push(v); if (rows.length === 3) console.log("methods:", rows.join(",")); };
  o.m().next().then((r) => done("obj:" + r.value));
  new C().im().next().then((r) => done("cls:" + r.value));
  C.sm().next().then((r) => done("stat:" + r.value));
}, 360);

// 12. (the out-of-profile cuts — asyncgen yield-star and the object-literal
// computed async-star method — pin outside this node-true corpus: the
// docs row and the t262 boundary phrases carry them, per the profile's
// deviation-pinning convention)
console.log("cuts-live:", "documented (deviations row + census phrases)");

// 13. the anonymous async generator expression mints the real face —
// the star peek rides the async call site (the sync sibling's  
// in test/generators.js pins the other peek); every row sits on its
// own 25ms band (inner +3ms timer fires at 363, this row at
// 420) — the CI race lesson of : order must never lean on
// runner speed, and 2ms gaps collapsed under a loaded mac runner
setTimeout(() => {
  const g = async function* () { yield 91; };
  g().next().then((r) => console.log("anon-async-expr:",
                                     JSON.stringify(r)));
}, 420);

// 14. a thenable awaited in the body — the asyncgen fork once skipped
// the thenable-queue line (it sat after the fork's early boundary
// return), so `yield await {then(res){...}}` parked forever; the
// t262 thenable-operand row caught the hang
setTimeout(() => {
  const thenable = { then: (res) => res("tv") };
  const g2 = async function* () { yield await thenable; };
  g2().next().then((r) => console.log("thenable-yield:",
                                      JSON.stringify(r)));
}, 450);

// 14. — a yielded promise is awaited at the yield site: the
// request settles with the resolved value at reaction time (the body
// does not wake), and a rejection throws into the body at the yield
// statement (catchable; an uncaught one rejects the pending request).
// Node 26-probed byte-identical.
const order241 = [];
async function* agg241() {
  try {
    yield Promise.reject(new Error("boom"));
    order241.push("after-yield");
  } catch (e) {
    order241.push("caught:" + e.message);
  }
  return "retval";
}
setTimeout(() => {
  const it = agg241();
  it.next().then(
    (r) => console.log("agg-rej:", JSON.stringify({ v: r.value, d: r.done })),
    (e) => console.log("agg-rej-rejected:", e.message))
    .then(() => console.log("agg-rej-order:", order241.join(",")));
}, 480);
async function* agg241u() {
  yield Promise.reject(new Error("uncaught-boom"));
  order241.push("unreachable");
}
setTimeout(() => {
  const it = agg241u();
  it.next().then(
    () => console.log("agg-rej-u: incorrectly resolved"),
    (e) => console.log("agg-rej-u:", e.constructor.name + ":" + e.message));
}, 510);
async function* agg241f() {
  yield Promise.resolve("resolved-value");
}
setTimeout(() => {
  const it = agg241f();
  it.next().then((r) => console.log("agg-resolve:", JSON.stringify({ v: r.value, d: r.done })));
}, 540);
