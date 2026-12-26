// The parameter-environment + TDZ laws — pinned byte-true
// against the Node 26 oracle. Three laws:
//
// 1. Parameter bindings instantiate at the call, not at first drive —
// for generator and async-generator calls too (spec ES2016): the
// arguments and every default/pattern initializer evaluate at g().
// 2. A parameter reference to itself or a later parameter inside a
// parameter initializer throws the spec's ReferenceError
// ("Cannot access '<name>' before initialization").
// 3. A lexical (let/const) reference before its initializer runs —
// in the same frame or through a captured closure — throws the
// same ReferenceError; a bare `let x;` is initialized to undefined.
//
// Out of scope, on purpose (out-of-profile remainder):
// writes to a TDZ binding throw too per spec — not implemented here.
// A closure capturing a parameter binding still reads the cell (open
// cells shadow-check correctly). `var` keeps spec hoisting.
//
// mikro answers byte-identically on every row below.

function show(label, fn) {
  try { console.log(label, fn()); } catch (e) { console.log(label, e.constructor.name); }
}

// — 1. parameter binding runs at the call —
function plain(a = (console.log("plain-default:", 1), "a")) { return a; }
console.log("plain-call returned:", plain());

function* gen(a = (console.log("gen-default:", 1), "a"), ...rest) {
  console.log("gen-body");
  return [a, rest];
}
const gi = gen(undefined, 1, 2);
console.log("gen: after call");
console.log("gen:", JSON.stringify(gi.next()));

async function agen(a = (console.log("agen-default:", 1), "a")) {
  console.log("agen-body");
  return a;
}
const ai = agen();
console.log("agen: after call");
ai.then(v => console.log("agen:", v));

function* genPat({a} = (console.log("gen-pattern:", 1), {a: 42})) { return a; }
console.log("genPat: created");
console.log("genPat:", genPat().next().value);

// — 2. parameter TDZ —
show("tdz-self", () => { function f(a = a) {} return f(); });
show("tdz-later", () => { function f(a = b, b = 2) { return a; } return f(); });
show("tdz-later-plain", () => { function f(a = b, b) { return a; } return f(); });
show("tdz-arrow", () => { const f = (a = b, b = 1) => a; return f(); });
show("tdz-gen", () => { function* g(a = b, b = 2) { return a; } const it = g(); return it; });
show("tdz-agen", () => { async function* g(a = b, b = 2) { yield a; } const it = g(); return it; });
show("tdz-method", () => { const o = { m(a = c, c = 3) { return a; } }; return o.m(); });
show("tdz-class", () => { class K { constructor(a = b, b = 2) {} } return new K(); });
show("tdz-static", () => { class K { static m(a = b, b = 2) {} } return K.m(); });
show("tdz-pattern-default", () => { function f({a} = b, b) {} return f(); });
show("tdz-pattern-leaf", () => { function f({a = b}, b) {} return f({}); });
show("earlier-ok", () => JSON.stringify((function f(a, b = a) { return [a, b]; })(7)));
show("default-arg-ok", () => JSON.stringify((function f(a, b = a * 2) { return [a, b]; })(4)));

// — 3. let/const TDZ —
try { console.log("before-init:", x); } catch (e) { console.log("before-init:", e.constructor.name); }
let x = 5;
console.log("after-init:", x);

let q;
console.log("let-no-init read:", q);
console.log("typeof-no-init:", typeof q);

try { console.log("closure-during-init:", (function () { return q2; })()); } catch (e) { console.log("closure-during-init:", e.constructor.name); }
let q2 = 5;

try { console.log("let-shadow:", (function () { return shadowed; })()); } catch (e) { console.log("let-shadow:", e.constructor.name); }
let shadowed = 1;

// — fresh-never-started laws (params bind at the call) —
function* fs(a = (console.log("fresh-bound:", 1), "a")) { return a; }
const r1 = fs().return(99);
console.log("fresh-return:", JSON.stringify(r1));
try { fs().throw(new TypeError("x")); } catch (e) { console.log("fresh-throw:", e.constructor.name); }
