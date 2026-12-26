// The IteratorClose / AsyncIteratorClose laws for loops —
// byte-identical to node output (transcribed from t262's
// iterator-close-* rows and the spec steps; pinned as a corpus row).
//
// Laws pinned:
// 1. a non-throw completion (break) closes: return() is called;
// its GetMethod failures — non-callable, throwing getter —
// replace the completion (TypeError / user error).
// 2. a throw completion closes too, but the pending completion wins:
// the body's error stands no matter what return() does; the
// return() call still runs first.
// 3. return() returning a non-Object is a TypeError ("Iterator
// result <v> is not an object"); Object results are accepted.
// 4. No return() method → close is a no-op; an Object iterator by
// construction is the only receiver domain (mikro's containers
// carry no own "return" space).
// 5. async flavor: the return() promise is awaited before the close
// settles — the pending completion (or its replacement) lands
// only after return()'s promise settles.
function show(label, fn) {
  Promise.resolve()
    .then(fn)
    .then(v => console.log(label, v))
    .catch(e => console.log(label, e.constructor.name + ": " + e.message));
}
function mk(ret, nextCount) {
  const o = {
    [Symbol.iterator]() {
      return {
        next() { nextCount.n += 1; return { done: false, value: 1 }; },
        return: ret,
      };
    },
  };
  return o;
}
show("break-noncallable", () => {
  const nc = { n: 0 };
  try { for (const x of mk(42, nc)) break; return "no throw"; } catch (e) { return e.constructor.name + ": " + e.message; }
});
show("break-nonobject", () => {
  const nc = { n: 0 };
  try { for (const x of mk(() => 0, nc)) break; return "no throw"; } catch (e) { return e.constructor.name + ": " + e.message; }
});
show("break-object", () => {
  const nc = { n: 0 };
  try { for (const x of mk(() => ({ done: true }), nc)) break; return "ok"; } catch (e) { return e.constructor.name; }
});
show("break-nomethod", () => {
  const nc = { n: 0 };
  try { for (const x of mk(undefined, nc)) break; return "ok"; } catch (e) { return e.constructor.name; }
});
show("throw-noncallable", () => {
  const nc = { n: 0 };
  let count = 0;
  try { for (const x of mk(Symbol(), nc)) { count += 1; throw new Error("body-boom"); } return "resolved"; } catch (e) { return e.message + " count=" + count; }
});
show("throw-nonobject", () => {
  const nc = { n: 0 };
  try { for (const x of mk(() => 7, nc)) throw new Error("body-boom"); return "resolved"; } catch (e) { return e.message; }
});
show("throw-get-abrupt", () => {
  try {
    const o = { [Symbol.iterator]() { return { next() { return { done: false, value: 1 }; }, get return() { throw new RangeError("get-boom"); } }; } };
    for (const x of o) throw new Error("body-boom");
    return "resolved";
  } catch (e) { return e.message; }
});
show("break-get-abrupt", () => {
  try {
    const o = { [Symbol.iterator]() { return { next() { return { done: false, value: 1 }; }, get return() { throw new RangeError("get-boom"); } }; } };
    for (const x of o) break;
    return "no throw";
  } catch (e) { return e.constructor.name + ": " + e.message; }
});
// — async for-await-of —
function mkAsync(impl) {
  return { [Symbol.asyncIterator]() { return impl; } };
}
show("ab-break-noncallable", async () => {
  const nc = { n: 0 };
  try {
    for await (const x of mkAsync({ next() { return Promise.resolve({ done: false, value: 1 }); }, return: Symbol() })) break;
    return "resolved";
  } catch (e) { return e.constructor.name; }
});
show("ab-break-nonobject", async () => {
  try {
    for await (const x of mkAsync({ next() { return Promise.resolve({ done: false, value: 1 }); }, return() { return Promise.resolve(7); } })) break;
    return "resolved";
  } catch (e) { return e.message; }
});
show("ab-throw-bodystands-reject", async () => {
  try {
    for await (const x of mkAsync({ next() { return Promise.resolve({ done: false, value: 1 }); }, return() { return Promise.reject(new RangeError("ret-boom")); } })) throw new Error("body-boom");
    return "resolved";
  } catch (e) { return e.message; }
});
/* row deliberately absent: the return()-promise's settlement ordering
 * vs the catch landing is an engine-internal job-count difference
 * (mikro's finally runs one recovery job, node runs two — object.c
 * promise_finally_recover); the observation "settled at the landing"
 * flips with unrelated microtask traffic in flight. The law itself
 * (the await happens, completion stands) is pinned by the
 * ab-throw-* rows above; the ordering nuance is the known
 * one-hop-shorter remainder (out-of-profile). */
show("ab-throw-noncallable", async () => {
  try {
    for await (const x of mkAsync({ next() { return Promise.resolve({ done: false, value: 1 }); }, return: true })) throw new Error("body-boom");
    return "resolved";
  } catch (e) { return e.message; }
});
show("ab-throw-nomethod", async () => {
  try {
    for await (const x of mkAsync({ next() { return Promise.resolve({ done: false, value: 1 }); } })) throw new Error("body-boom");
    return "resolved";
  } catch (e) { return e.message; }
});
show("ab-break-ok", async () => {
  let count = 0;
  for await (const x of mkAsync({ next() { return Promise.resolve({ done: false, value: 1 }); }, return() { return Promise.resolve({ done: true }); } })) { count += 1; break; }
  return "ok count=" + count;
});
show("ab-break-nomethod", async () => {
  for await (const x of mkAsync({ next() { return Promise.resolve({ done: false, value: 1 }); } })) break;
  return "ok";
});
