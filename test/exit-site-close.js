// The exit-site IteratorClose laws — byte-identical to node
// output.
//
// An abrupt completion (a `return`, an outer-targeting `break` or
// `continue`) leaving a for-of/for-await loop must close the abandoned
// iterator, interleaved with the `finally` wrappers it crosses in
// exact spec unwinding order (innermost first) — node's law:
// IteratorClose runs for every non-normal completion, spec 13.7.5.x /
// iterator-close-via-return and iterator-close-via-continue in t262.
//
// Laws pinned:
// 1. `return` inside a (custom-iterator) for-of body closes it —
// innermost constructs first: the inner loop's close, then the
// finallys it crosses, then the outer loop's close.
// 2. `break outer` from a nested for-of closes both iterators, with
// the crossed finally between them.
// 3. `continue outer` from a nested for-of behaves the same.
// 4. The abrupt value survives: the caller receives exactly what
// was returned (the finally may observe but not swallow it).
// 5. for-await: the return() promise is awaited before the close
// settles and before the return propagates.
const log = [];
const iter = (tag, limit = Infinity) => ({
  [Symbol.iterator]() {
    let n = 0;
    return {
      next() { if (++n > limit) return { done: true }; return { done: false, value: tag }; },
      return() { log.push(tag + " return"); return {}; },
    };
  },
});

function a() {
  for (const x of iter("A1")) {
    try {
      for (const y of iter("A2")) { return "A-done"; }
    } finally {
      log.push("A finally");
    }
  }
}
log.push("a: " + a());

outer: for (const x of iter("B1")) {
  try {
    for (const y of iter("B2")) { break outer; }
  } finally {
    log.push("B finally");
  }
  log.push("B after-try");
}
log.push("B: done");

outer2: for (const x of iter("C1", 2)) {
  try {
    for (const y of iter("C2")) { continue outer2; }
  } finally {
    log.push("C finally");
  }
  log.push("C after-try");
}
log.push("C: done");

function d() {
  for (const x of iter("D1")) {
    try {
      for (const y of iter("D2")) {
        try { return "D-done"; } finally { log.push("D inner-fin"); }
      }
    } finally {
      log.push("D outer-fin");
    }
  }
}
log.push("d: " + d());

async function e() {
  const agen = async function* () {
    try { yield "one"; yield "two"; } finally { log.push("gen finally"); }
  };
  for await (const x of agen()) {
    log.push("awaited " + x);
    return "E-early";
  }
  return "unreachable";
}
e().then(v => { log.push("e: " + v); console.log(log.join("\n")); });
