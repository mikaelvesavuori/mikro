// The inclusive stdlib tier: the statics and prototype members every
// library feature-detect reaches for. Namespaces carry the same MFn
// identities the receiver arms resolve by name, so the trio
// (typeof-namespace, call, ===) all tell the truth. All output is
// node-diffed byte-for-byte.
const nsTypes = [
  typeof String.prototype.padStart, typeof String.prototype.repeat,
  typeof String.prototype.codePointAt, typeof String.prototype.trimStart,
  typeof Number.prototype.toFixed, typeof Map.prototype.get,
  typeof Set.prototype.has, typeof Promise.prototype.then,
  typeof Boolean.prototype.toString,
];
console.log("namespaces:", nsTypes.join(","));
console.log("identity:",
  "ab".startsWith === String.prototype.startsWith,
  (new Map()).get === Map.prototype.get,
  [].map === [].map);
// String statics
console.log("fromCharCode:", String.fromCharCode(97, 98, 65536 + 65),
  String.fromCharCode(NaN, Infinity).charCodeAt(1));
console.log("fromCodePoint:", String.fromCodePoint(0x41, 0xD800, 0x1F600),
  String.fromCodePoint(0x1F600).length);
try { String.fromCodePoint(-1); console.log("fromCP-oob: ACCEPTED — BAD"); }
catch (e) { console.log("fromCP-oob:", e.constructor.name); }
// String.prototype additions
console.log("trim:", "|" + " x ".trimStart() + "|" + " x ".trimEnd() + "|");
console.log("codePointAt:", "a😀".codePointAt(1), "abc".codePointAt(-1),
  "abc".codePointAt(99), "\uDC00".codePointAt(0));
console.log("localeCase:", "aÉ".toLocaleUpperCase(), "aÉ".toLocaleLowerCase());
console.log("replaceAll:", "aXbXc".replaceAll("X", "-"), "ab".replaceAll("", "-"),
  "aaa".replaceAll("aa", "b"), "xXx".replaceAll(/X/g, "y"));
try { "x".replaceAll(/X/, "y"); console.log("rmAll-noG: ACCEPTED — BAD"); }
catch (e) { console.log("rmAll-noG:", e.constructor.name, e.message); }
// Array additions
console.log("of:", JSON.stringify(Array.of(1, "a", null)), Array.of().length);
console.log("at:", [1, 2, 3].at(-1), [1, 2].at(5), [1, 2].at(-5));
console.log("fill:", JSON.stringify([1, 2, 3, 4, 5].fill(0, -3, -1)),
  [1, 2].fill(9, 5, 7).length);
console.log("copyWithin:", JSON.stringify([1, 2, 3, 4].copyWithin(0, 2)),
  JSON.stringify([1, 2, 3, 4, 5].copyWithin(-2)));
console.log("flat:", JSON.stringify([[1, [2]], [3]].flat()),
  JSON.stringify([[1, [2]], [3]].flat(2)),
  [[[[[1]]]]].flat(Infinity).length === 1);
console.log("flatMap:", JSON.stringify([[1], [2]].flatMap((x) => x)),
  JSON.stringify([1, 2].flatMap((x) => [x, x * 10])));
// Number statics
console.log("isInteger:", [Number.isInteger(4.7), Number.isInteger(NaN),
  Number.isInteger("5"), Number.isInteger(Infinity),
  Number.isInteger(2 ** 53)].join(","));
console.log("isSafeInteger:", [Number.isSafeInteger(2 ** 53),
  Number.isSafeInteger(2 ** 53 - 1), Number.isSafeInteger(-0),
  Number.isSafeInteger("x")].join(","));
// Object.is — SameValue (distinct from === on ±0 and NaN)
console.log("Object.is:", Object.is(0, -0), Object.is(NaN, NaN),
  Object.is("a", "a"), Object.is(3, 3), Object.is(3, "3"));
// Math additions
console.log("Math:", Math.hypot(3, 4), Math.cbrt(27),
  Math.atan2(1, 1).toFixed(3), Math.clz32(0), Math.clz32(-1),
  Math.imul(-1, 0xFFFFFFFF), Math.imul(3, 3));
// URI family — reserved chars stay literal in the URI forms
console.log("encodeURI:", encodeURI("a b/c?d=e&f#g"), encodeURI("é😀"));
console.log("decodeURI:", decodeURI("a%20b/c"), decodeURI("%2F%3F%23%20"));
console.log("encComponent:", encodeURIComponent("a b/c"), encodeURIComponent("é"));
try { decodeURI("%E0%A4%A"); console.log("decURI-bad: ACCEPTED — BAD"); }
catch (e) { console.log("decURI-bad:", e.constructor.name, e.message); }
// global isFinite — spec coercion, unlike Number.isFinite
console.log("isFinite:", isFinite("42"), isFinite(NaN), isFinite("x"));
