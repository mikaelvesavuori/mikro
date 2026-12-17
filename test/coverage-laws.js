/* — the coverage rows: faces never driven by the corpus —
 * the container mutator family, the array head/tail mutators,
 * setImmediate, the Boolean/Symbol/Number statics — the probes
 * found three real bugs before pinning (the
 * error-face ToString law, the whole Object.prototype.toString
 * bracket matrix, the boolean proto-identity arm), all fixed
 * here. Pinned byte-true vs the Node 26 oracle. */

// — Set/Map/WeakSet mutators (cold: m_set_add/delete/clear, native_map_*)
{
  const s = new Set([2, 1]);
  console.log("set:", s.add(9).size, s.has(1), s.delete(1), s.has(1), s.size);
  s.clear();
  console.log("set-clear:", s.size, s.has(9));
  const m = new Map([["a", 1]]);
  console.log("map:", m.has("a"), m.get("a"), m.delete("a"), m.has("a"), m.size);
  m.set("b", 2);
  m.clear();
  console.log("map-clear:", m.size, m.has("b"));
  const ws = new WeakSet();
  const o1 = {};
  console.log("weakset-refuse:", (() => { try { ws.add(5); return "no-throw"; } catch (e) { return e.message; } })());
  console.log("weakset:", ws.add(o1) === ws, ws.has(o1), ws.delete(o1), ws.has(o1));
  console.log("weakset-refuse2:", (() => { try { ws.has(5); return "no-throw"; } catch (e) { return e.message; } })());
}

// — Array head/tail mutators and reverse (cold: native_* shift/unshift/reverse)
{
  const a = [1, 2, 3];
  console.log("arr:", a.reverse() === a, JSON.stringify(a), a.shift(), JSON.stringify(a), a.unshift(9, 8) === a ? "self" : "?", JSON.stringify(a));
  console.log("arr-empty-shift:", [].shift(), [].unshift(1), JSON.stringify([]));
}

// — the Boolean/Symbol/Number/isNaN statics (cold: native_boolean_toString,
// native_symbol_description, native_global_is_nan, native_number_*)
console.log("statics:", true.toString(), false.toString(), Boolean.prototype.toString.call(true), Symbol("sym").description, isNaN("5"), isFinite("5"), Number.isFinite("5"), Number.isNaN(NaN), typeof Number("6"), (5).toString(2), (255).toString(16), (0.5).toString(), true.toString === Boolean.prototype.toString);

// — the Error ctor faces (cold: native_(ref|syntax)_error_ctor) and the
// error-face ToString law (find: "Name: message", the bare
// name when the message is empty)
console.log("errs:", new SyntaxError("s").name, new SyntaxError("s").message, new ReferenceError("r").name, String(new SyntaxError("s")), String(new Error()), String(new TypeError("t")), `${new RangeError("r")}`, Object.assign(new Error("m"), { name: "MyErr" }).toString());

// — Object.prototype.toString's bracket matrix (find: the
// flat kinds and arrays/functions/errors now tag spec-true)
{
  const t = Object.prototype.toString;
  console.log("ots:", t.call("ab"), t.call(5), t.call(true), t.call(undefined), t.call(null), t.call([]), t.call({}), t.call(() => 1), t.call(new Map()), t.call(new WeakMap()), t.call(new Error("x")), t.call(new SyntaxError("y")), t.call(new Date()), t.call(Promise.resolve(1)), t.call(Symbol.iterator), t.call(new Set()), t.call(new WeakSet()));
}

// — the timer-family callback arguments (find: the timeout,
// periodic and immediate families forward their extra args; the
// immediate takes them from position 1)
setImmediate((v, w) => console.log("im-args:", v, w), 42, "z");
setTimeout((...a) => console.log("to-args:", JSON.stringify(a)), 5, 9, 8);
console.log("timer-row-end");

// — Error.prototype.toString — the family's own face (the whole family
// inherits it; custom names render; the bracket form stays on the
// Object flat toString)
console.log("err-toString:", Error.prototype.toString.call({ name: "N", message: "M" }), new SyntaxError("s").toString(), Object.prototype.toString.call(new Error("x")));

// — the borrowed-face finds (the bracket rewrite's ASan catch):
// Array.prototype.toString is the join (a real segment now, identity
// with the planted proto), String.prototype.toString the identity —
// both were coincidental borrows of the Object flat before. The
// fn-flat field on this row is a hand-expected out-of-profile deviation:
// micro's fn faces resolve the Object-flat toString where node's
// functions carry their own — Function.prototype.toString is now the real
// law : source text for closures, [native code] for natives —
// not the flat Object arm (node-verified: false)
console.log("proto-toString:", [3, 4].toString(), [3, [4]].toString(), [null, undefined].toString(), "abc".toString(), ({}).toString(), (() => 1).toString === Object.prototype.toString ? "fn-flat" : "?", [3, 4].toString === Array.prototype.toString, "abc".toString === String.prototype.toString);

// — the regex faces' attribute law: nothing enumerable-own —
// Object.keys(/a/g) is [], JSON.stringify(/a/g) is {} and the bracket
// tag is [object RegExp] — and lastIndex is writable, non-enum,
// non-configurable. node keeps source/flags/booleans on the prototype
// as accessors; the remodel implements exactly that (hidden slots
// + prototype accessors), so the printed shape is byte-identical to
// node — pinned node-true here (own-plant deviation
// removed).
{
  const r = /a(b)?/g;
  console.log("rx-attrs:", Object.keys(r).length, JSON.stringify(r), JSON.stringify([r, 1]), JSON.stringify({ q: r }), Object.getOwnPropertyNames(r).join("|"), JSON.stringify(Object.getOwnPropertyDescriptor(r, "lastIndex")));
  const r2 = new RegExp("b", "g");
  console.log("rx-ctor-attrs:", Object.keys(r2).length, JSON.stringify(r2));
}

// removed-deviation (→ ): node's SetFunctionName infers
// an anonymous fn/arrow/class's name from the binding it is stored to.
// mikro now implements the NamedEvaluation law across declarators,
// plain-identifier assignments, parameter defaults, class field
// initializers (public/private, static/instance) and object-literal
// static-key pairs — anonymous defs bound to a simple name take it;
// explicit names still beat assignment faces; computed refs do not
// infer (node truth). Array-element bindings never infer (node law).
console.log("fn-name-assignment:", (function fnE1() {}).name, (function () {}).name, (() => 2).name, (function* gE() {}).name);
var fnVar = function () {};
let fnLet = () => 3;
console.log("fn-name-inference:", fnVar.name, fnLet.name, ({ k: function () {} }).k.name, ({ m: () => 1 }).m.name, [function () {}][0].name);

// documented deviation (the mikrotext census): V8's loose
// Date.parse family — hand-written dates, sub-4-digit years,
// two-digit legacy years — return real values in node; the profile
// parses the ECMA ISO forms only and answers NaN for every other
// shape (deviations §1: a zone-less date-time is UTC where node uses
// the machine zone — same deviation class, no twin prints it).
console.log("date-parse-loose-NaN:", Number.isNaN(Date.parse("202")), Number.isNaN(Date.parse("69-01-01")), Number.isNaN(Date.parse("March 5, 2026")));

// — (the sidecar lane): refusal-class parity for the
// non-http scheme — engine-neutral. Both engines reject the scheme
// before any bytes move (pure promise rejection, no IO, no network
// — deterministic in both). The exact text is a mikro profile face —
// pinned in sidecar-gate/native-refuse.expected.txt, not here.
fetch("ftp://127.0.0.1/pub/x").then(
  () => console.log("lane-scheme-class:", "ACCEPTED?!"),
  (e) => console.log("lane-scheme-class:", e instanceof TypeError ? "TypeError-before-wire" : "?" + e.name)
);
