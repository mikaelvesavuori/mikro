/* async/Promise tier — sync-settling universe; reactions run inline. */

async function fortyTwo() { return 42; }
fortyTwo().then(function (v) { console.log("basic:", v); });

Promise.resolve(7).then(function (v) { return v * 2; })
    .then(function (v) { console.log("chain:", v); });

async function boom() { throw new Error("nope"); }
boom().then(
    function (v) { console.log("bad-ok"); },
    function (e) { console.log("caught:", e.message, e instanceof Error); });

async function add1(v) { return v + 1; }
add1(41).then(function (v) { console.log("add:", v); });

async function awaitChain() {
    const a = await Promise.resolve(21);
    const b = await Promise.resolve(a + 21);
    return b;
}
awaitChain().then(function (v) { console.log("await:", v); });

Promise.all([Promise.resolve(1), Promise.resolve(2), 3, Promise.resolve(4)])
    .then(function (a) { console.log("all:", a[0], a[1], a[2], a[3], a.length); });

new Promise(function (resolve, reject) { resolve(99); })
    .then(function (v) { console.log("executor:", v); });

new Promise(function (resolve, reject) { throw new Error("ctor-boom"); })
    .catch(function (e) { console.log("ctor-throw:", e.message); });

async function willReject() {
    await Promise.resolve(0);
    throw new RangeError("late");
}
willReject().catch(function (e) { console.log("late-reject:", e.message, e instanceof RangeError); });

Promise.resolve(1).then(function () { throw new Error("handler-threw"); })
    .catch(function (e) { console.log("handler-reject:", e.message); });

Promise.resolve("through").finally(function () { console.log("finally ran"); })
    .then(function (v) { console.log("finally-value:", v); });

/* finally passes the rejection through too */
const failP = new Promise(function (resolve, reject) { reject("rej-reason"); });
failP.finally(function () { console.log("finally2 ran"); })
    .catch(function (e) { console.log("finally2:", e); });

/* finally with a throwing handler: the rejection replaces the value */
Promise.resolve("v").finally(function () { throw new Error("fin"); })
    .then(function () { console.log("fin-bad-ok"); },
          function (e) { console.log("fin-throw:", e.message); });

/* multiple handlers on one promise run in creation order */
const p = Promise.resolve("order");
p.then(function (v) { console.log("first:", v); });
p.then(function (v) { console.log("second:", v); });

/* await a non-promise value: the value itself */
async function awaitPlain() { const v = await 5; return v + 1; }
awaitPlain().then(function (v) { console.log("await-plain:", v); });

/* try/catch inside an async body catches an awaited rejection */
const rej = new Promise(function (resolve, reject) { reject("inner"); });
async function catchInside() {
    try {
        await rej;
        console.log("inner-no-throw");
    } catch (e) {
        console.log("inner-caught:", e);
    }
}
catchInside();

/* an async body throwing with no inner handler rejects its promise */
async function outerThrow() {
    throw new TypeError("outer-boom");
}
outerThrow().catch(function (e) { console.log("outer-caught:", e.message, e instanceof TypeError); });

/* class async methods */
class Probe {
    async value() { return "method-value"; }
    async boom2() { throw new Error("method-boom"); }
}
const pr = new Probe();
pr.value().then(function (v) { console.log("method:", v); });
pr.boom2().catch(function (e) { console.log("method-catch:", e.message); });

/* async function expression */
const arrowAsync = async function () { return "arrow-body"; };
arrowAsync().then(function (v) { console.log("fn-expr:", v); });

/* async arrow */
const arrowAsync2 = async () => "arrow2-body";
arrowAsync2().then(function (v) { console.log("arrow:", v); });

/* nested async calls */
async function inner() { return "inner-v"; }
async function outer() { const v = await inner(); return "outer-" + v; }
outer().then(function (v) { console.log("nested:", v); });

/* captured mutable local across an await */
async function capture() {
    let n = 10;
    const add = function () { n += 1; return n; };
    const a = await Promise.resolve(add());
    const b = await Promise.resolve(add());
    return a + "/" + b;
}
capture().then(function (v) { console.log("capture:", v); });

/* awaiting a pending promise inside an async body suspends the body and
 * resumes when the promise settles . A timer settles it. */
async function pendingAwait() {
    await new Promise(function (resolve) { setTimeout(resolve, 5); });
    console.log("pending-resumed");
    return "resumed";
}
pendingAwait().then(function (v) { console.log("pending-value:", v); });

/* a pending rejection resumes the body by throwing at the await site, so
 * the body's own try/catch catches it */
async function pendingReject() {
    try {
        await new Promise(function (resolve, reject) {
            setTimeout(function () { reject(new Error("pend-boom")); }, 5);
        });
        console.log("pending-reject-no-throw");
    } catch (e) {
        console.log("pending-reject-caught:", e.message);
    }
    return "recovered";
}
pendingReject().then(function (v) { console.log("pending-reject-value:", v); });

/* a captured mutable local survives suspension: the closure and the
 * resumed frame must stay the same binding (upvalue re-open).
 * The second hop re-arms at its actual resume time, so its deadline
 * must stay clear of every other chain's deadline (the 10ms ur-late
 * timer armed at script start) — a converged deadline raced under CI
 * and flipped the order under load; 30ms puts the print ~35ms
 * out, 25ms from anything else. */
async function captureSuspend() {
    let n = 1;
    const bump = function () { n += 1; return n; };
    await new Promise(function (r) { setTimeout(r, 5); });
    const a = bump();
    await new Promise(function (r) { setTimeout(r, 30); });
    return a + "/" + bump();
}
captureSuspend().then(function (v) { console.log("capture-suspend:", v); });

/* order pin (deviation #18): reactions run as a FIFO
 * microtask queue drained at script end, after every loop callback,
 * and at each await that finds its promise pending; an await of a
 * pending promise suspends (body or entry frame) and resumes as a
 * microtask, in node's order. An await of a settled promise continues
 * synchronously for now (node defers it one microtask — ).
 * Unhandled rejections sweep at loop quiescence, so mikro has no
 * `ur listener`-mid-run line by design. */
console.log("sync-end");

// unhandled-rejection tracking: handled paths must stay silent and green
Promise.reject(new Error("direct-catch")).catch(e => console.log("ur catch:", e.message));
(async () => { try { await Promise.reject(new Error("awaited")); } catch (e) { console.log("ur await:", e.message); } })();
const lateP = Promise.reject(new Error("late"));
setTimeout(() => lateP.catch(e => console.log("ur late:", e.message)), 300);
/* 300ms is the band-lint law: the "late" print only needs to be
 * after the sync sweep, never inside the chains' band */
process.on("unhandledRejection", (reason, promise) => console.log("ur listener:", reason.message, typeof promise.then === "function"));
Promise.reject(new Error("listener-owns"));
console.log("ur paths registered");

/* top-level await : the program frame itself parks at
 * the await; the loop drives everything armed before the park, and the
 * continuation resumes in node's order — it must not reorder any of the
 * pins above (that is why this section is last). The reject hop re-arms
 * at resume time, so it gets a deadline clear of every other chain
 * (the 10ms ur cluster) — the converged-deadline lesson. */
await new Promise(function (r) { setTimeout(r, 5); });
console.log("top-level-resumed");
try {
    await new Promise(function (resolve, reject) {
        setTimeout(function () { reject(new Error("top-boom")); }, 40);
    });
    console.log("top-level-no-throw");
} catch (e) {
    console.log("top-level-caught:", e.message);
}
console.log("top-level-done");
