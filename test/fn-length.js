// fn.length (the fn-value identity family) — the arity law:
// the number of formal parameters before the first defaulted one
// (rest never counts); bound trampolines answer max(0, target.length −
// boundArgs). The gap that is not here on purpose: resident natives
// (Math.max.length) — the arity-per-registry-entry table is out-of-profile,
// out-of-profile, not shipped; mikro answers undefined there (documented).
// Inline named class expressions are not probed in operand position —
// the documented /deviation-#32 miscompile (probes bind consts).
// Pinned byte-true vs the Node 26 oracle.
function decl(a, b, c) { return a; }
const arrow = (x, y = 1, z) => x + y + z;
const gen = function* g(a) { yield a; };
const rest = (x, ...r) => r.length;
class C { constructor(a, b, c) {} }
const bound = decl.bind(null, 1, 2);
console.log("decl   :", decl.length);
console.log("arrow  :", arrow.length);
console.log("gen    :", gen.length);
console.log("rest   :", rest.length);
console.log("class  :", C.length);
console.log("arrowA :", (a => a).length);
console.log("none   :", (() => 0).length);
console.log("bound  :", bound.length);
console.log("bound2 :", bound.bind(null, 3).length);
console.log("bound3 :", decl.bind(null).length);
console.log("async  :", (async function(a, b) {}).length);
console.log("shorth :", ({ m(a, b) {} }.m).length);
console.log("getter :", Object.getOwnPropertyDescriptor(({ get x() {} }), "x").get.length);
console.log("smeth  :", (class { static sm(a) {} }.sm).length);
console.log("defaul :", (function f2(a, b = 1) {}).length);
console.log("dfparr :", (function f3(a, b, c = 1, d) {}).length);
console.log("dflt   :", (function f4(a = 1, b) {}).length);
console.log("bounddf:", (function f5(x, y = 1, z) {}).bind(null, 1).length);
console.log("bndsd  :", (function f6(x, y = 1, z, w) {}).bind(null, 1, 2, 3).length);
console.log("genrest:", (function* f7(a, b, ...r) {}).length);
console.log("asyncs :", (async function f8(a, b, c = 1) {}).length);
console.log("gengen :", (function* f9(a, b = 1, c) {}).length);
const C2 = class { constructor(a, b = 1, c) {} };
console.log("clsdf  :", C2.length);
console.log("stctor :", new C2().constructor.length);
