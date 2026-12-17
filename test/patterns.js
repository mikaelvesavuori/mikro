// Destructuring declarations + spread (literals, calls, objects).
// Output must match test/patterns.expected byte-for-byte.

const obj = { name: "mikro", version: 1, nested: { deep: { x: 42 } } };
const { name, version } = obj;
console.log(name, version);

const { name: renamed, missing = "dflt" } = obj;
console.log(renamed, missing);

const { nested: { deep: { x } } } = obj;
console.log("deep:", x);

// defaults evaluate at their leaf, after the initializer
let calls = [];
function side(k, v) { calls.push(k); return v; }
const { a = side("da", 1), b = side("db", 2) } = { a: 11 };
console.log("order:", a, b, calls);
calls = [];
const { p = side("dp", 10), q = side("dq", 20) } = { p: 3 };
console.log("order2:", calls);

// arrays: elements, elisions, rest over arrays and strings
const [first, , third] = [10, 20, 30];
console.log(first, third);
const [head, ...tail] = [1, 2, 3, 4];
console.log("tail:", head, tail);
const [x2, y2, ...rest] = "abcdef";
console.log("str:", x2, y2, rest);

// for-of over patterns, with per-iteration closures
const pairs = [{ k: "a", v: 1 }, { k: "b", v: 2 }];
let out = "";
for (const { k, v } of pairs) out += `${k}${v} `;
console.log("of-pat:", out);
const fs2 = [];
for (const [i2, s2] of [["zero", 0], ["one", 1]]) fs2.push(() => `${i2}=${s2}`);
console.log(fs2[0](), fs2[1]());

// a default may reference an earlier leaf; nested defaults work
const { nested: { deep = { x: -1 } } = {} } = { nested: { deep: { x: 7 } } };
console.log("nested-dflt:", deep.x);

// multiple declarators mix patterns and plain names
let m1 = 0, { m2 = 5 } = { m2: 9 }, m3 = 3;
console.log("multi:", m1, m2, m3);

// patterns inside functions, defaults reading earlier bindings
function pick(o) {
  const { lo = 0, hi = lo + 10 } = o;
  return [lo, hi];
}
console.log(pick({ lo: 5 }), pick({ hi: 2 }));

// cells stay live across the pattern's slot bookkeeping
const { c1, f = () => c1 } = { c1: 7 };
console.log("cell-live:", f());
let g1;
{
  const { k } = { k: 1 };
  const { m } = { m: 2 };
  g1 = () => k + m;
}
console.log("seq-cells:", g1());

// classic for with a pattern initializer (rare, but esbuild keeps it)
for (let { a } = { a: 2 }; a < 6; a += 2) console.log("tick", a);

// spread
const base = [1, 2];
console.log("lit:", [...base, 3, ...[4, 5]]);
console.log("str-arr:", [..."xy"]);
const add = (a, b, c) => a + b + c;
console.log("call:", add(...[1, 2, 3]));
console.log("mix:", add(1, ...[2, 3]));
console.log(...["host", "spread", 42]);

const calc = { mul(a, b) { return a * b; } };
console.log("invoke:", calc.mul(...[6, 7]));

const o1 = { a: 1, b: 2 };
const o2 = { ...o1, b: 3, c: 4 };
console.log("obj:", o2.a, o2.b, o2.c);
const o3 = { x: 9, ...{ y: 10, x: 11 } };
console.log("override:", o3.x, o3.y);
console.log("null-spread:", { ...null, ok: 1 }.ok);
const interleaved = { ...{ p: 1 }, x: 10, ...{ q: 2 } };
console.log("multi-spread:", interleaved.p, interleaved.x, interleaved.q);
console.log("holed:", [, ..."ab"]);
const keyed = { 0: "z", ...{ p: 9 } };
console.log("keyed:", keyed[0], keyed.p);

// object rest in destructuring — own enumerable string keys minus those
// bound at this level, insertion order; the source object is untouched
const restSrc = { a: 1, b: 2, c: 3 };
const { a: restA, ...restOnly } = restSrc;
console.log("obj rest:", restA, JSON.stringify(restOnly), JSON.stringify(restSrc));
const { b: renamedB, ...restKept } = restSrc;
console.log("obj rest renamed:", renamedB, JSON.stringify(restKept));
const nestedRest = { p: { q: 1, r: 2, s: 3 }, keep: "k" };
const { p: { q: nq, ...nestedInner }, ...nestedOuter } = nestedRest;
console.log("obj rest nested:", nq, JSON.stringify(nestedInner), JSON.stringify(nestedOuter));
const arrRest = { 0: "x", 1: "y", 2: "z" };
const { 0: firstEl, ...arrRestRest } = arrRest;
console.log("obj rest num keys:", firstEl, JSON.stringify(arrRestRest));
const { absentKey, ...restOfAbsent } = { real: 7 };
console.log("obj rest absent:", absentKey === undefined, JSON.stringify(restOfAbsent));

// — expression-position assignment patterns (the cover grammar) —
var px, py;
var pv = { a: 1, b: 2 };
var pr = { a: px, b: py } = pv;
console.log("init pos:", pr === pv, px, py);
var pz1, pz2;
var pr2 = ([pz1, pz2] = [5, 6]);
console.log("array cover:", pr2.length, pz1, pz2);
var msh, pn;
({ m: msh, q: pn } = { m: 1, q: 2 });
console.log("paren stmt:", msh, pn);
function patInBlock() {
  var inFn2 = 0;
  if (true) { ({ p2: inFn2 } = { p2: 42 }); }
  return inFn2;
}
console.log("in-block:", patInBlock());
var pn1, pd1, pdefault;
var pr3 = { a: { b: pn1 }, c: [pd1], d: pdefault = 99 } = { a: { b: 7 }, c: [8] };
console.log("nested+default:", pr3.a.b, pn1, pd1, pdefault);
var prest, pfirst;
var pr6 = ({ k1: pfirst, ...prest } = { k1: 1, k2: 2, k3: 3 });
console.log("obj-rest assign:", pfirst, prest.k2, prest.k3, pr6.k1);
var pa, pb, prest2;
var pr8 = ([pa, , pb, ...prest2] = [1, 2, 3, 4, 5]);
console.log("holes+rest:", pa, pb, prest2.length, pr8[0]);

// — pattern parameters: the deferral fix (arguments-slot collision) —
function pp1(a, { x }, c) { return [a, x, c]; }
console.log("pp mixed:", JSON.stringify(pp1(1, { x: 2 }, 3)));
function pp2({ x } = { x: 7 }) { return x; }
console.log("pp default:", pp2(), pp2({ x: 9 }));
function pp3([...rest]) { return rest.length; }
console.log("pp rest:", pp3([1, 2, 3]));
function pp4(a, [b, { c }]) { return a + b + c; }
console.log("pp nested:", pp4(1, [2, { c: 3 }]));
const ppArrow = ({ q, w }) => q + w;
console.log("pp arrow:", ppArrow({ q: 4, w: 5 }));
class PK { m({ z }) { return z; } }
console.log("pp method:", new PK().m({ z: 6 }));
function pp5(a = 1, { x }) { return [a, x]; }
console.log("pp default-before:", JSON.stringify(pp5(0, { x: 2 })));
function pp6(a, [b]) { arguments[0] = 2; return [a, b]; }
console.log("pp + arguments cube:", JSON.stringify(pp6(1, [5])));

// — the async-iteration census admitted the t262 asyncgen dstr
// rows and surfaced four pattern laws the profile claims; pinned here
// node-true. A pattern's trailing comma and elision-only arrays parse
// everywhere (the builder once left the closer for the caller and every
// param-position tail died); a nested pattern's default fires on an
// undefined source, the leaf law, both sides (array element and object
// property chain).
function pt1({ a1, b1, }) { return a1 + b1; }
console.log("pt obj-tail:", pt1({ a1: 1, b1: 2 }));
function pt2([n1, , n2,]) { return n1 + n2; }
console.log("pt ary-tail:", pt2([1, 40, 2]));
var [,] = [];
console.log("pt elision-only:", "ok");
var pt3 = ([, , ]) => "arrow";
console.log("pt arrow-elision:", pt3([]));
var { w: { n3 } = { n3: 5 } } = { w: undefined };
console.log("pt nested-default:", n3);
function pt4([[n4, n5, n6] = [4, 5, 6]]) { return n4 + n5 + n6; }
console.log("pt param-default:", pt4([]));
function pt5({ deep: { n7 } = { n7: 9 } } = {}) { return n7; }
console.log("pt chain-default:", pt5({ deep: undefined }), pt5());
