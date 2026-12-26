/* the console/format tier, the
 * WHATWG text codecs, structuredClone and DOMException — node-true
 * laws, pinned byte-for-byte (expected generated from the Node 26
 * oracle). */
import { format } from "node:util";

/* util.format: the directive walk, the %% collapse inside it, and the
 * no-following-arg pass-through */
console.log(format("x %s %d %j", "str", 7, { k: 1 }));
console.log(format("%s %% ok", 1), "|" + format("100%%") + "|");
console.log(format("%i %f", "3.7", "0x1A"));
console.log(format("%d %i %f", "12abc", "9zz", "3.5foo"));
console.log(format("%s %s %s", undefined, [1, 2, 3], { o: 1 }));
console.log(format("leftover:", "a", "b", 3));
console.log(format(format("%% literal %z unknown"), "||"));

/* console: the same walk, -0 signed in the print domain */
console.log(-0, "%d", -0);
console.log("depth:", { a: { b: { c: { x: 1 } } } });
console.log("mapset:", new Map([[1, "a"]]), new Set([1, 2]), new Map(), new Set());

/* TextDecoder: WHATWG utf-8, boundary handling */
const td = new TextDecoder();
console.log(td.decode(new Uint8Array([104, 105])));
console.log(td.decode(new Uint8Array([0xc3, 0xa9])).length === 1);
console.log(td.decode(new Uint8Array([0xc3])).length,
            td.decode(new Uint8Array([0xe2, 0x82])).length,
            td.decode(new Uint8Array([0xed, 0xa0, 0x80])).length,
            td.decode(new Uint8Array([0xff])).length);
console.log(td.encoding, td.fatal, td.ignoreBOM);
console.log(new TextDecoder("UTF8").encoding,
            new TextDecoder("unicode-1-1-utf-8").encoding);
console.log(td.decode(new Uint8Array([0xef, 0xbb, 0xbf, 65])) === "A");
console.log(new TextDecoder("utf-8", { ignoreBOM: true })
    .decode(new Uint8Array([0xef, 0xbb, 0xbf, 65])).length === 2);
console.log(new TextDecoder("utf-8", { fatal: true, ignoreBOM: true }).fatal,
            new TextDecoder("utf-8", { fatal: true, ignoreBOM: true }).ignoreBOM);
try { new TextDecoder("bogus").decode(new Uint8Array()); } catch (e) {
    console.log("label:", e.constructor.name, e.message);
}
try { new TextDecoder("utf-8", { fatal: true }).decode(new Uint8Array([0xc3])); } catch (e) {
    console.log("fatal:", e.constructor.name, e.message);
}

/* TextEncoder: boundary encode, lone surrogates to FFFD bytes */
const te = new TextEncoder();
console.log(te.encoding, te.encode("h\u00e9llo").length, te.encode("a\ud800b").length);
let hex = "";
const enc = te.encode("hi");
for (let i = 0; i < enc.length; i++) hex += enc[i].toString(16);

/* structuredClone: the value-model deep copy */
const sc = structuredClone;
const o = { a: 1, b: { c: [1, "x"] } };
const c = sc(o);
c.b.c[0] = 9;
console.log(o.b.c[0], c.b.c[0]);
const cyc = { x: 1 }; cyc.self = cyc;
console.log(sc(cyc).self !== cyc, sc(cyc).x, sc(cyc).self.self.x);
console.log(JSON.stringify(sc({ u: undefined, n: null, s: "str", d: 3.5, t: true })));
const m2 = sc(new Map([[1, { v: 1 }]])), st2 = sc(new Set([{ s: 1 }]));
console.log(m2.get(1).v, m2 instanceof Map, st2 instanceof Set);
const ta2 = sc(new Uint8Array([1, 2, 3]));
ta2[0] = 9;
console.log(ta2[0], ta2.length, ta2[2]);
console.log(JSON.stringify(sc({ get g() { return 42; }, plain: 1 })));
console.log(Object.keys(sc(Object.defineProperty({ z: 1 }, "h",
    { value: 7, enumerable: false, writable: false }))).join(","));
const e2 = sc(new Error("m"));
console.log(e2.message, e2.name, JSON.stringify(Object.keys(e2)), e2 instanceof Error);
class Err2 extends Error {}
console.log(sc(new Err2("m")) instanceof Err2, sc(new Err2("m")) instanceof Error);
const re2 = sc(/ab/gi);
console.log(re2 instanceof RegExp, re2.source, re2.flags);
console.log(sc([1, , 3]).length, 1 in sc([1, , 3]));
const proto = Object.create({ inherited: 1 }); proto.own = 2;
console.log(sc(proto).own, sc(proto).inherited);
for (const [what, val] of [["fn", () => 1], ["sym", Symbol("x")],
                            ["weakset", new WeakSet()], ["weakmap", new WeakMap()],
                            ["url", new URL("https://x.dev/")],
                            ["usp", new URLSearchParams("a=1")],
                            ["headers", new Headers()]]) {
    try { sc(val); console.log("refusal " + what + ": NO"); }
    catch (e) { console.log("refusal " + what + ":", e.name, e.constructor.name); }
}
console.log(Object.is(sc(-0), -0), sc(4) + 1, typeof sc("plain"));

/* DOMException: the global the refusals mint */
const dx = new DOMException("m", "DataCloneError");
console.log(dx.name, dx.message, JSON.stringify(Object.keys(dx)), dx instanceof DOMException);
console.log(new DOMException().name, JSON.stringify(new DOMException().message));

/* encode() returns a genuine Uint8Array (instanceof / byteLength / buffer) —
 * the boundary fix pin */
const teOut = te.encode("h\u00e9llo");
console.log("te/type:", Object.prototype.toString.call(teOut));
console.log("te/instanceof:", teOut instanceof Uint8Array, teOut.byteLength,
            teOut.byteOffset, teOut.buffer instanceof ArrayBuffer);
console.log("te/empty:", te.encode("").length, te.encode("").byteLength);
