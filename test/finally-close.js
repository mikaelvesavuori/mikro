// The finally-close cell-detach law — byte-identical to node
// output.
//
// A throw unwinding through a `finally` must close the loop's custom
// iterator exactly once, and writes to outer-scope bindings captured
// by closures must be visible after the close — mikro's frame-wide
// OP_CLOSE_SLOTS at the end of every finally call detached captured
// cells *before* the close ran, so the owning frame read stale slot
// values (node prints 1; mikro printed 0; and 2; mikro printed 1).
//
// 1. module top-level, custom @@iterator, throw through `finally`:
// the return() call runs and its writes to the outer binding are
// visible to the catch that follows.
// 2. the desync is general, not iterator-specific: a captured
// binding written via a closure inside a finally wrapper stays
// visible after it — the frame's own reads and the closure's
// cell must agree.
let n = 0;
const o = {
  [Symbol.iterator]() {
    return {
      next() { return { done: false, value: 1 }; },
      return() { n += 1; return {}; },
    };
  },
};
try {
  for (const x of o) { try { throw new Error("inner-boom"); } finally { console.log("finally ran"); } }
} catch (e) {
  console.log("caught:", e.message, "| n =", n);
}
let m = 0;
const h = () => { m += 1; return m; };
try { try { throw new Error("y"); } finally { console.log("inside finally, h() =", h()); } } catch (e) { console.log("caught, m =", m); }
console.log("after, h() =", h(), "m =", m);
