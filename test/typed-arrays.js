// Typed arrays + ArrayBuffer + DataView: the byte-world
// tier — kinds, overloads, element conversion, views on a shared
// buffer, DataView endianness and bounds, iteration, and the shared
// prototype methods. Node 26 is the oracle. Views/carriers hold their
// named layer as ordinary own props ; the enumeration machinery
// (for-in, spread, Object.assign, JSON) honors it (follow-through).
import { getRandomValues } from "crypto";

const u8 = new Uint8Array(4);
u8[0] = 255; u8[1] = 256; u8[2] = -1; u8[3] = 3.9;
console.log("elems:", u8[0], u8[1], u8[2], u8[3], "len", u8.length);

// overloads
console.log("len-ctor:", new Uint8Array(3).length, new Uint8Array(0).byteLength);
console.log("prim-str:", new Uint8Array("3").length, new Uint8Array("abc").length, new Uint8Array(1.9).length);
console.log("from-arr:", Array.from(new Uint8Array([1, 2, 300])).join(","));
console.log("cross-kind-copy:", new Int16Array(new Uint8Array([1, 2, 255])).join(","));

// wrap-around and clamp-with-round-half-to-even
const i8 = new Int8Array([200, -200, 128]);
console.log("wrap:", i8[0], i8[1], i8[2]);
const c8 = new Uint8ClampedArray([255.9, 256.5, -3, 10.4, 10.5, 10.6]);
console.log("clamp:", c8[0], c8[1], c8[2], c8[3], c8[4], c8[5]);

// float storage rounds to the declared precision
const f32 = new Float32Array(1);
f32[0] = Math.PI;
console.log("f32-rounds:", f32[0] === Math.fround(Math.PI));

// views on a shared buffer share the bytes
const buf = new ArrayBuffer(8);
const a16 = new Uint16Array(buf, 2, 2);
a16[0] = 0xBEEF;
const b8 = new Uint8Array(buf);
console.log("shared-view:", a16.byteOffset, a16.length, b8[2], b8[3]);
console.log("shared-id:", a16.buffer === buf, a16.BYTES_PER_ELEMENT, Uint16Array.BYTES_PER_ELEMENT);

// subarray shares storage; slice copies
const base = new Uint8Array([10, 20, 30, 40]);
const sub = base.subarray(1, 3);
sub[0] = 99;
console.log("subarray:", base.join(","), sub.buffer === base.buffer);
const copy = base.slice(1, 3);
copy[0] = 77;
console.log("slice:", base.join(","), copy.join(","));

// DataView: big-endian by default, explicit little-endian; bounds
const db = new ArrayBuffer(4);
const dv = new DataView(db);
dv.setInt16(0, 0x1122);
console.log("dv-be:", dv.getInt16(0), db.byteLength, dv.byteOffset);
dv.setInt16(2, 0x3344, true);
console.log("dv-le:", dv.getInt16(2, true), dv.getUint8(2), dv.getUint8(3));
console.log("dv-float:", dv.byteLength, dv.byteOffset);

// iteration protocol, for-of, spread
const src = new Uint8Array([9, 8, 7]);
const seen = [];
for (const v of src) seen.push(v);
console.log("for-of:", seen.join(","));
console.log("spread:", [...src].join(","));
console.log("keys:", [...src.keys()].join(","), "values:", [...src.values()].join(","));
console.log("entries:", [...src.entries()].map(p => p[0] + ":" + p[1]).join(","));
const it = src[Symbol.iterator]();
console.log("sym-iter:", it.next().value, it.next().value, it.next().value, it.next().done);
console.log("iter-ident:", src.values === src[Symbol.iterator],
            src[Symbol.iterator] === Uint8Array.prototype[Symbol.iterator]);

// the shared prototype methods
console.log("at:", src.at(0), src.at(-1), src.at(5));
console.log("map-join:", new Uint8Array([1, 255]).map(x => x + 1).join(","));
console.log("filter:", new Uint8Array([1, 200, 3]).filter(x => x > 100).join(","));
console.log("reduce:", new Uint8Array([1, 2, 3, 4]).reduce((a, b) => a + b, 0));
console.log("reduce-right:", new Uint8Array([1, 2, 3, 4]).reduceRight((a, b) => a + b, 0));
console.log("find:", new Uint8Array([5, 6, 7]).find(x => x > 5));
console.log("find-index:", new Uint8Array([5, 6, 7]).findIndex(x => x > 5));
console.log("includes:", new Float64Array([NaN]).includes(NaN), new Uint8Array([1]).includes(2));
console.log("index-of:", new Uint8Array([5, 6, 5]).indexOf(5), new Uint8Array([5, 6, 5]).lastIndexOf(5));
console.log("fill:", new Uint8Array(3).fill(7).join(","));
console.log("copy-within:", new Uint8Array([1, 2, 3, 4, 5]).copyWithin(0, 2).join(","));
console.log("reverse:", new Uint8Array([1, 2, 3]).reverse().join(","));
console.log("sort:", new Uint8Array([10, 2, 30, 1]).sort().join(","));
console.log("to-string:", new Uint8Array([1, 2]).toString());
console.log("every-some:", new Uint8Array([2, 4]).every(x => x % 2 === 0),
            new Uint8Array([1, 4]).some(x => x % 2 === 0));
console.log("of-static:", Uint8Array.of(1, 2, 3).join(","), Int8Array.of(300, -300).join(","));
console.log("from-static:", Uint8Array.from([9, 8, 7]).join(","));
console.log("from-mapfn:", Uint8Array.from([1, 2, 3], x => x * 10).join(","));
const dst = new Uint8Array(3);
dst.set(new Uint8Array([7, 8]), 1);
console.log("set-ta:", dst.join(","));
const dst2 = new Uint8Array(3);
dst2.set([9, 8, 7]);
console.log("set-arr:", dst2.join(","));

// instanceof and the per-kind constructors
const k = new Int32Array(1);
console.log("instanceof:", k instanceof Int32Array, k instanceof Uint8Array,
            k instanceof Object, k.constructor === Int32Array);
console.log("bpe:", Int8Array.BYTES_PER_ELEMENT, Int16Array.BYTES_PER_ELEMENT,
            Int32Array.BYTES_PER_ELEMENT, Float64Array.BYTES_PER_ELEMENT,
            Int32Array.prototype.BYTES_PER_ELEMENT);

// oob writes are silently dropped (spec); the length is locked
const o = new Uint8Array(1);
o[5] = 99;
console.log("oob-write:", o[0], o.length);

// Object.* reflection rides the indices
const ref = new Uint8Array([4, 5]);
console.log("okeys:", Object.keys(ref).join(","), Object.values(ref).join(","),
            JSON.stringify(Object.entries(ref)));
let fk = [];
for (const key in ref) fk.push(key);
console.log("for-in:", fk.join(","));
console.log("gopn:", Object.getOwnPropertyNames(ref).join(","));

// structuredClone of the views (clone-codec pin covers the codecs)
const cloned = structuredClone(new Uint8Array([1, 300, 7]));
console.log("clone:", cloned.join(","), cloned.constructor.name);

// crypto fills a real typed array in place and returns it
const rnd = new Uint8Array(8);
const ret = getRandomValues(rnd);
console.log("grv:", ret === rnd, rnd.length);

// named foreign props are ordinary own props on views (the
// views/carriers model — the flat "keep no descriptor state" law is
// lifted; integer indices stay exotic, named props are ordinary own)
o.what = 1;
console.log("named-foreign:", o.what, Object.getOwnPropertyNames(o).join(","));

/* object bracket tags and the JSON law (node-true) */
console.log("tag-call:", Object.prototype.toString.call(new Uint8Array([1])));
console.log("tag-clamped:", Object.prototype.toString.call(new Uint8ClampedArray([1])));
console.log("tag-dv:", Object.prototype.toString.call(new DataView(new ArrayBuffer(2))));
console.log("tag-ab:", Object.prototype.toString.call(new ArrayBuffer(2)));
console.log("tag-f64:", Object.prototype.toString.call(new Float64Array([1])));
console.log("json-ta:", JSON.stringify(new Uint8Array([1, 258])));
console.log("json-clamped:", JSON.stringify(new Uint8ClampedArray([0, 300])));
console.log("json-f64:", JSON.stringify(new Float64Array([1.5, NaN, Infinity])));
console.log("json-dv:", JSON.stringify(new DataView(new ArrayBuffer(0))));
console.log("json-ab:", JSON.stringify(new ArrayBuffer(0)));
console.log("json-empty-ta:", JSON.stringify(new Uint8Array(0)));
console.log("json-pretty:", JSON.stringify(new Uint8Array([65, 66]), null, 2));

/* %TypedArray% intrinsic (the typed-array tier) — node 26 oracle */
const ta = Object.getPrototypeOf(Uint8Array);
console.log("ta-name:", ta.name, ta.length);
console.log("ta-typeof:", typeof ta, ta === Object.getPrototypeOf(Int8Array));
console.log("ta-proto-proto:", Object.getPrototypeOf(ta.prototype) === Object.prototype);
console.log("kind-chain:", Object.getPrototypeOf(Uint8Array.prototype) === ta.prototype);
console.log("kind-ctor:", Uint8Array.prototype.constructor === Uint8Array);
console.log("sh-ctor:", ta.prototype.constructor === ta);
console.log("inst-ta:", new Uint8Array(1) instanceof ta, new Int8Array(1) instanceof ta, new Float64Array(1) instanceof ta);
console.log("inst-kind:", new Uint8Array(1) instanceof Uint8Array, [] instanceof ta, new DataView(new ArrayBuffer(1)) instanceof ta);
console.log("ta-call:", (() => { try { ta(); return "no-throw"; } catch (e) { return e.name + "|" + e.message; } })());
console.log("ta-new:", (() => { try { new ta(); return "no-throw"; } catch (e) { return e.name + "|" + e.message; } })());
console.log("from-of-shared:", ta.from === Uint8Array.from, ta.of === Uint8Array.of, Uint8Array.from === Int8Array.from);
console.log("kind-own-fromof:", Object.getOwnPropertyDescriptor(Uint8Array, "from"));
console.log("kind-proto-descs:", Object.getOwnPropertyDescriptor(Uint8Array.prototype, "constructor").writable, Object.getOwnPropertyDescriptor(Uint8Array.prototype, "BYTES_PER_ELEMENT").value);
console.log("iter:", ta.prototype[Symbol.iterator] === ta.prototype.values, ta.prototype[Symbol.iterator].name);
console.log("kind-iter-own:", Object.getOwnPropertyDescriptor(Uint8Array.prototype, Symbol.iterator));
console.log("tag-inst:", new Uint8Array(1)[Symbol.toStringTag], new Int8Array(2)[Symbol.toStringTag]);
console.log("tag-dv-ab:", new DataView(new ArrayBuffer(1))[Symbol.toStringTag], new ArrayBuffer(1)[Symbol.toStringTag]);
console.log("tag-protos:", Uint8Array.prototype[Symbol.toStringTag], ta.prototype[Symbol.toStringTag], DataView.prototype[Symbol.toStringTag]);
console.log("tag-getter-name:", Object.getOwnPropertyDescriptor(ta.prototype, Symbol.toStringTag).get.name);
console.log("buf-getter-name:", Object.getOwnPropertyDescriptor(ta.prototype, "buffer").get.name);
console.log("bl-get-bad:", (() => { try { Object.getOwnPropertyDescriptor(ta.prototype, "byteLength").get.call({}); } catch (e) { return e.name; } })());
console.log("ta-global:", typeof TypedArray);
console.log("bytes-pe-kind:", Uint8Array.prototype.BYTES_PER_ELEMENT, ta.prototype.BYTES_PER_ELEMENT);

/* enumeration machinery over views (follow-through: for-in,
 * spread, Object.assign and JSON all honor the views/carriers named
 * layer) */
const et = new Int32Array([10, 20]);
Object.defineProperty(et, "zz", { value: "zee", enumerable: true });
Object.defineProperty(et, "hidden", { value: "no", enumerable: false });
const ek = [];
for (const key in et) ek.push(key);
console.log("enum-forin:", ek.join(","));
console.log("enum-spread:", JSON.stringify({...et}));
const eRestTa = new Int32Array([1, 2, 3]);
Object.defineProperty(eRestTa, "zz", { value: "zee", enumerable: true });
const { 0: eRestZero, ...eRestRest } = eRestTa;
console.log("enum-rest:", eRestZero, JSON.stringify(eRestRest));
const eab = new ArrayBuffer(8);
Object.defineProperty(eab, "label", { value: "AB", enumerable: true, writable: true });
console.log("enum-forin-ab:", (() => { const ks = []; for (const k in eab) ks.push(k); return ks.join(","); })());
console.log("enum-spread-ab:", JSON.stringify({...eab}));
const edv = new DataView(new ArrayBuffer(8));
Object.defineProperty(edv, "label", { value: "DV", enumerable: true, writable: true });
console.log("enum-forin-dv:", (() => { const ks = []; for (const k in edv) ks.push(k); return ks.join(","); })());
console.log("enum-assign-from-ta:", JSON.stringify(Object.assign({}, et)));
console.log("enum-assign-into-ta:", JSON.stringify(Object.assign(et, {0: 55, label: "L"})), et.label);
console.log("enum-assign-into-ab:", typeof eab.label === "string" ? eab.label : "?");
Object.assign(edv, {label: "L2"});
console.log("enum-assign-into-dv:", edv.label);
console.log("enum-json-ta:", JSON.stringify(et));
console.log("enum-json-ab:", JSON.stringify(eab));
console.log("enum-json-dv:", JSON.stringify(edv));
console.log("enum-json-list-0:", JSON.stringify(et, ["0"]));
console.log("enum-json-list-zz:", JSON.stringify(et, ["zz"]));
console.log("enum-json-list-both:", JSON.stringify(et, ["0", "zz"]));
console.log("enum-json-replacer:", JSON.stringify(et, (k, v) => k === "zz" ? "R" : v));
const eAcc = new Int32Array([7]);
eAcc.sink = "init";
Object.defineProperty(eAcc, "acc", {
    set(v) { this.sink = "got:" + v; },
    get() { return "read:" + this.sink; },
});
Object.assign(eAcc, {acc: "hello"});
console.log("enum-assign-accessor:", eAcc.sink);
console.log("enum-json-getter:", JSON.stringify(eAcc, ["acc"]));
const eS = new Int32Array(0);
Object.defineProperty(eS, "a", { enumerable: true, configurable: true, get() { delete eS.b; return 1; } });
Object.defineProperty(eS, "b", { value: 2, enumerable: true, configurable: true });
console.log("enum-snapshot:", JSON.stringify(eS));
