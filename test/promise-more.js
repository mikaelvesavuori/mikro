/* — the combinator family: race / any / allSettled / try, all
 * node-verified byte-for-byte (the expected file is regenerated from
 * node). Timers are deadline-separated per the converged-deadline law. */
const log = (...a) => console.log(...a);

/* race: first settled wins */
Promise.race([
    new Promise((r) => setTimeout(() => r("slow"), 20)),
    Promise.resolve("fast"),
]).then((v) => log("race-settled:", v));
Promise.race([
    Promise.reject(new Error("early-rej")),
    new Promise((r) => setTimeout(r, 10)),
]).then(null, (e) => log("race-reject:", e.message));
Promise.race([
    new Promise((r) => setTimeout(() => r("timer"), 10)),
    new Promise(() => {}),
]).then((v) => log("race-pending-vs:", v));

/* any: first fulfillment wins */
Promise.any([
    Promise.reject(new Error("a1")),
    Promise.resolve("won"),
    Promise.reject(new Error("a2")),
]).then((v) => log("any-won:", v));
Promise.any([
    Promise.reject(new Error("x1")),
    Promise.reject(new Error("x2")),
]).then(null, (e) => log(
    "any-aggregate:",
    e instanceof AggregateError, e.name, e.message,
    e.errors.length, e.errors[e.errors.length - 1].message,
    Object.keys(e).length, JSON.stringify(e)));

/* allSettled: every outcome recorded at its index */
Promise.allSettled([
    Promise.reject(new Error("s1")),
    Promise.resolve(42),
    "plain",
    new Promise((r) => setTimeout(() => r("late"), 10)),
]).then((v) => log("allSettled:", JSON.stringify(v)));

/* try: sync throw, plain return, args, promise return */
Promise.try(() => { throw new Error("try-boom"); })
    .then(null, (e) => log("try-throw:", e.message));
Promise.try((a, b) => a + b, 20, 22).then((v) => log("try-args:", v));
Promise.try(() => Promise.resolve("try-async")).then((v) => log("try-p:", v));

/* resolve(thenable): the resolver's [[Resolve]] duty */
Promise.resolve({ then(res) { res(77); } }).then((v) => log("resolve-thenable:", v));
new Promise((res) => res({ then(_r, rej) { rej(new Error("res-th-boom")); } }))
    .then(null, (e) => log("resolve-thenable-reject:", e.message));

/* error enumerability (spec): message/name/errors are non-enumerable */
const err = new Error("x");
log("err-json:", JSON.stringify(err), "keys:", Object.keys(err).length);
const agg = new AggregateError([1], "boom");
log("agg-json:", JSON.stringify(agg), "keys:", Object.keys(agg).length, "agg-errors:", agg.errors[0]);

log("script end");
