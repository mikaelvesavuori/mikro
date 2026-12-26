// strings
const s = "  Hello, World!  ";
console.log(s.trim());
console.log(s.trim().toUpperCase(), s.trim().toLowerCase());
console.log("abc".indexOf("b"), "abcabc".lastIndexOf("b"), "abc".at(-1));
console.log("mikro-runtime".includes("run"), "mikro".startsWith("mi"), "mikro".endsWith("ro"));
console.log("abcdef".slice(1, 4), "abcdef".slice(-3), "abcdef".substring(4, 1));
console.log("a,b,,c".split(","), "xyz".split(""), "a b c".split(" ", 2));
console.log("ha".repeat(3), "5".padStart(3, "0"), "5".padEnd(3, "*"));
console.log("one fish".replace("fish", "cat"), "abc".concat("-", "def"));
console.log("k".charCodeAt(0), typeof "".charAt(99), [..."ab"].length);
// Math
console.log(Math.abs(-3), Math.ceil(2.1), Math.floor(2.9), Math.round(2.5), Math.round(-2.5));
console.log(Math.max(1, 9, 3), Math.min(), Math.sqrt(16), Math.pow(2, 10), Math.trunc(-3.7));
console.log(Math.PI > 3.14 && Math.PI < 3.15, Math.sign(-9));
console.log(typeof Math.random(), Math.random() >= 0 && Math.random() < 1);
// JSON
const doc = { name: "piko", ports: [8080, 8443], on: true, nil: null, opt: undefined, deep: { x: [1, "two"] } };
const enc = JSON.stringify(doc);
console.log(enc);
console.log(JSON.stringify(doc, null, 2));
const back = JSON.parse(enc);
console.log(back.name, back.ports[1], back.on, back.nil, back.opt);
console.log(JSON.stringify("he\"llo"), JSON.stringify(42), JSON.stringify([undefined, 1]));
console.log(JSON.parse('{"a":[1,2,{"b":null}],"c":"done"}').a[2].b, JSON.parse('  [1, 2.5e2] ')[1]);
// Object / Array statics
const obj = { a: 1, b: 2 };
console.log(Object.keys(obj), Object.values(obj), Object.entries(obj));
console.log(Array.isArray([1]), Array.isArray("no"));
const merged = Object.assign({}, { a: 1 }, { b: 2, a: 9 });
console.log(merged.a, merged.b);
// array callbacks
const xs = [3, 1, 4, 1, 5];
console.log(xs.map(x => x * 2));
console.log(xs.filter(x => x > 2));
let acc = 0;
xs.forEach(function (v, i) { acc += v * i; });
console.log("acc:", acc);
console.log(xs.reduce((a, b) => a + b, 100));
console.log(xs.find(x => x > 3), xs.findIndex(x => x === 4));
console.log(xs.some(x => x === 9), xs.every(x => x > 0));
console.log(xs.sort(), xs.sort((a, b) => b - a));
console.log(xs.slice(1, 3), xs.concat([9], 8).length, xs.includes(4));
console.log([1, 2, 3].sort((a, b) => a - b).join("|"));
// globals as values
const M = Math;
console.log(M.floor(1.9), typeof console, typeof Math, typeof JSON);
const up = "shout".toUpperCase;
console.log(up.call ? "has-call" : "no-call");
console.log([1, 2, 3].map(function (n) { return n + this.k; }, { k: 10 }));
console.log("captured:", (() => { const f = "abc".toUpperCase; return f.call ? 1 : 0; })());

// Function.prototype.call/apply — target re-binding per spec; bound
// receivers still win over re-binding (frozen at bind time)
function peekTag() { return this ? this.tag : "undefined-this"; }
console.log("call:", peekTag.call({ tag: "bag" }));
console.log("apply:", peekTag.apply({ tag: "sack" }, []));
console.log("call args:", (function (a, b) { return a + b; }).call(null, 3, 4));
console.log("apply args:", (function (a, b, c) { return a * 100 + b * 10 + c; }).apply(null, [7, 8, 9]));
console.log("apply empty:", (function () { return "bare"; }).apply(null, null));
const frozenCtx = peekTag.bind({ tag: "frozen" });
console.log("bound wins over call:", frozenCtx.call({ tag: "rebind" }));
// toJSON — the consult (spec: a callable toJSON on every serialized
// value, member key as argument, exceptions propagate)
console.log("tojson-date:", JSON.stringify(new Date(1760000000000)));
console.log("tojson-date-invalid:", JSON.stringify(new Date(NaN)));
console.log("tojson-date-member:", JSON.stringify({ when: new Date(1760000000000) }));
const tojon = { toJSON(k) { return "key:" + k; } };
console.log("tojson-own:", JSON.stringify(tojon), "|", JSON.stringify({ k: tojon }));
console.log("tojson-nested:", JSON.stringify({ a: [tojon, { b: tojon }] }));
console.log("tojson-url:", JSON.stringify(new URL("https://x.dev/")));
console.log("tojson-class:", JSON.stringify(new (class { toJSON(k) { return "p:" + k; } })()));
console.log("tojson-non-callable:", JSON.stringify({ toJSON: 5 }));
console.log("tojson-undefined-member:", JSON.stringify({ a: { toJSON() { return undefined; } }, b: 1 }));
console.log("tojson-undefined-array:", JSON.stringify([{ toJSON() { return undefined; } }]));
const fntojson = function f() { return 1; };
fntojson.toJSON = function (k) { return "fn:" + k; };
console.log("tojson-fn-own:", JSON.stringify(fntojson));
// process.memoryUsage — presence and shape only (figures are volatile)
console.log("memoryUsage:", typeof process.memoryUsage, Object.keys(process.memoryUsage()).join(","));
// process.execPath + console.debug — presence and shape only (the path itself is engine/host-volatile)
console.log("execPath:", typeof process.execPath, process.execPath.length > 0, process.execPath.charAt(0) === "/");
console.log("debug:", typeof console.debug, typeof console.info, typeof console.warn);
console.debug("debug-works");
