/* — the eight-new-packages census rows. The laws below come
 * from real package twins (mikrohash: digest encodings, extends-ctor,
 * Buffer JSON; mikrosign: namespace imports, timingSafeEqual;
 * mikroformat: for-in nullish, Date-arg+getTime; mikrolog:
 * randomUUID, process.stdout, node:module) and are pinned node-true.
 * The package twins themselves are the vendor gates (mikrohash-gate,
 * mikrosign-gate, mikroformat-gate). */
import { createHash, createHmac, timingSafeEqual, randomUUID } from "node:crypto";

// — digest encodings: the binary/latin1 pair (mikrohash's 'binary'
// face is the raw Buffer + subarray; JSON.stringify rides toJSON)
{
  const bin = createHash("sha256").update("abc").digest("binary");
  const lat = createHash("sha256").update("abc").digest("latin1");
  console.log("digest-enc:", bin === lat, bin.charCodeAt(0) === 0xba, bin.length, createHash("sha256").update("abc").digest("hex").length);
  console.log("digest-json:", JSON.stringify(createHash("sha256").update("abc").digest().subarray(0, 4)));
}
// — the extends-class constructor identity (the mikrohash twin: the
// extends mint never planted it, so e.constructor named the base)
class CErr extends Error {}
class Base {}
class Kid extends Base {}
console.log("ctor-id:", (new CErr()).constructor === CErr, (new CErr()).constructor.name, (new Kid()).constructor === Kid, (new Kid()).constructor === Base);

// — for-in over undefined enumerates nothing (spec; the mikroformat
// toNormalized path hit it with an unpassed schema)
{
  let n = 0;
  for (const k in undefined) n++;
  for (const k in null) n++;
  for (const k in 5) n++;
  for (const k in "ab") n++; /* strings enumerate their indices */
  const acc = [];
  for (const k in { a: 1, b: 2 }) acc.push(k);
  console.log("forin-nullish:", n, acc.join("|"));
}
// — timingSafeEqual (mikrosign's verify core) with node's length law
console.log("tse:", timingSafeEqual(Buffer.from("a1", "hex"), Buffer.from("a1", "hex")), timingSafeEqual(Buffer.from("a1", "hex"), Buffer.from("b2", "hex")), (() => { try { return timingSafeEqual(Buffer.from("a1", "hex"), Buffer.from("a1a1", "hex")); } catch (e) { return e.message.split("\n")[0]; } })());

// — the namespace import (mikrosign's bundle shape: esbuild preserves
// `import * as` for external builtins) — bound above via the named
// form too; assert the namespace math directly
import * as nsTest from "node:crypto";
console.log("ns-import:", typeof nsTest.createHash, nsTest === (await import("node:crypto")) ? "same" : "fresh");

// — crypto.randomUUID (the logging family's id stamp): shape + version
{
  const u = randomUUID();
  console.log("uuid:", /^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/.test(u), u.length, randomUUID() !== randomUUID());
}
// — process.stdout.write: verbatim, no console formatting (mikrolog's
// echo channel); the boolean back
{
  const r = process.stdout.write("stdout-verbatim\n");
  process.stderr.write("");
  console.log("streams:", typeof r, typeof process.stdout.write, typeof process.stderr.write);
}
// — the Date number-arg mint (mikrolog's timestamp core) + getTime
{
  const d = new Date(1712345678901);
  console.log("date-arg:", d.getTime(), d.toISOString());
  console.log("date-nan:", (() => { const x = new Date(NaN); return x.getTime() !== x.getTime() ? "NaN" : "?"; })(), (() => { try { new Date(NaN).toISOString(); return "no-throw"; } catch (e) { return e.name; } })());
  // (the string form — new Date("2019-01-01") — parses per spec since
  // Date remodel; the ISO subset answers NaN for the loose
  // family, as pinned in coverage-laws / census )
}
// — the named function expression (esbuild's __commonJS prelude):
// carries `(cb, mod) => function __require() {...}` for every inlined
// CommonJS dependency. The name is a const binding visible only inside
// the body (and the
// default-param prelude), holding the closure itself; the function's
// name property is the explicit one (beats every assignment face);
// nothing hoists outside.
{
  const commonJS = (cb, mod) => function __require() {
    return mod || cb(), mod;
  };
  console.log("nfe-arrow:", typeof commonJS(() => 1, { x: 2 }), JSON.stringify(commonJS(() => 1, { x: 2 })()));
  const maker = function outer(n) {
    const down = function rec(k) { return k <= 0 ? (rec === down ? 100 : 1) : k + rec(k - 1); };
    return down(n);
  };
  console.log("nfe-rec:", maker(3), maker.name, (function inner3() { return "x"; }).name);
  const dv = function dflt(a = dflt) { return typeof a; };
  console.log("nfe-default:", dv());
  // (assigning the self-name inside the body rides micro's standing
  // compile-time const refusal — every const write in the profile is
  // a static error, where node throws at runtime; out-of-profile in
  // deviations, so it cannot ride this node-oracle row)
  console.log("nfe-outer:", typeof inner3 === "undefined" ? "hidden" : "leak");
}
// — the named function expression tier's other laws: the declarative
// static (`static spans;`) whose uninitialized ClassField record read
// stack garbage as its initializer def index, and the class `prototype`
// plant leaking enumerable into Object.keys + for-in on both mints.
{
  class Many { static a; static b = 1; static c; static d = 2; }
  console.log("decl-statics:", Many.a, Many.b, Many.c, Many.d, Object.keys(Many).join("|"));
  class Base {}
  class Kid extends Base { static k = 1; static plain; }
  console.log("pt-statics:", Object.keys(Kid).join("|"), Kid.plain, Kid.k);
  let acc = [];
  for (const key in Kid) acc.push(key);
  console.log("pt-forin:", acc.join("|"));
  function fnp() {}
  fnp.x = 5;
  console.log("fn-own-props:", Object.keys(fnp).join("|"), JSON.stringify({ q: fnp }));
}

// — (the mikrotext census): Date.parse — the ECMA ISO family
// (the logging/messaging packages parse their own toISOString output;
// mikrotext gates room + message expiry on it). All-UTC per deviations §1;
// V8's loose formats ("202", two-digit years, longhand month names)
// answer NaN — that divergence is out-of-profile in deviations and pinned in
// coverage-laws, never here.
{
  console.log("date-parse:", Date.parse("2038-01-19T03:14:08.000Z"), Date.parse("2000-01-01"), Date.parse("2026-11"), Date.parse("2026"), Date.parse("2026-12-11T08:30:00+01:00"));
  const t = 1796976629295;
  console.log("date-roundtrip:", Date.parse(new Date(t).toISOString()) === t, new Date(Date.parse("2026-12-11T08:30:00.123Z")).toISOString());
  console.log("date-parse-bad:", Number.isNaN(Date.parse("nope")), Number.isNaN(Date.parse("2026-13-01")), Number.isNaN(Date.parse("2026-12-32T00:00:00Z")));
}

// — the picomatch twin's three engine finds, node-oracle pinned.
{
  // 1. Annex-B regex identity escapes (ajv's URI family: \: \# —
  // V8 non-u lets any non-alphanumeric stand for itself)
  console.log("re-id-esc:", /a\:b/.test("a:b"), /x\#y/.test("x#y"), /[a\-z]/.test("-"), /1\,2/.test("1,2"), /\=v/.test("=v"));
  // 2. the BMP \uXXXX escape (ES3 baseline; \u{...} stays the out-of-profile
  // u-flag tier — yaml's lexer family)
  console.log("re-u-esc:", /\u0061/.test("a"), /[\u00E9]/.test("caf\u00e9".slice(3)), /\u4e2d/.test("\u4e2d\u6587"), /[\x2E\u3002\uFF0E\uFF61]/.test("."));
  // 3. the lazy-optional kernel: run() yields one body outcome, so a
  // greedy `(?:(...)...) ?` whose body holds choices never re-asked
  // for the next one when the continuation failed. The parse-time
  // (AY|Y) rewrite fixed it; these are the minimal shapes that were
  // wrong in the wild (picomatch's globstar `**/*.js` compile).
  console.log("re-lazy-opt:", /^(?:(?:.)*?)?a$/.test("bbba"), /^(?:(.)*?)?a$/.test("bbba"), /^(?:(?:ab)*?)?a$/.test("ababa"), /^(?:(?:.)*?\/)?z$/.test("a/b/z"), /^(?:(?:.)*?\/)?z$/.test("z"));
  console.log("re-globstar:", /^(?:(?!\.)(?:(?:(?!(?:^|\/)\.).)*?)\/)?(?!\.)(?=.)[^/]*?\.js\/?$/.test("a/b/y.js"), /^(?:(?!\.)(?:(?:(?!(?:^|\/)\.).)*?)\/)?(?!\.)(?=.)[^/]*?\.js\/?$/.test("x.js"), /^(?:(?!\.)(?:(?:(?!(?:^|\/)\.).)*?)\/)?(?!\.)(?=.)[^/]*?\.js\/?$/.test("a/.hidden.js"));
  // 4. Object.assign's kind law: fn statics (picomatch installs its
  // whole facade via Object.assign(fn, ...)), array and string
  // indices — sources and targets
  {
    const f = function g() { return 1; };
    Object.assign(f, { x: 5, y: "s" });
    console.log("assign-fn-tgt:", f.x, f.y, Object.keys(f).join("|"));
    const c = Object.assign(function h() {}, f);
    console.log("assign-constexpr:", c.x, JSON.stringify(Object.assign({}, ["a"])), JSON.stringify(Object.assign({}, c)));
    console.log("assign-str-src:", JSON.stringify(Object.assign({}, "xy")));
  }
  // 5. the string-search position argument: ToIntegerOrInfinity,
  // then [0, len]; NaN is 0 everywhere except lastIndexOf (+infinity).
  {
    const s = "abc";
    console.log("str-pos:", "abcabc".indexOf("c", 6), "abcabc".indexOf("", 10), "abcabc".indexOf("abc", 3), "abcabc".indexOf("abc", 4), "abcabc".indexOf("c", 10), s.indexOf("a", -2.9), "abcabc".indexOf("c", 17));
    console.log("str-lastpos:", "abcabc".lastIndexOf("c", 1), "abcabc".lastIndexOf("c", 10), "abcabc".lastIndexOf("a", 0), "abcabc".lastIndexOf("", 99), s.lastIndexOf("a", -1), s.lastIndexOf("", NaN), s.lastIndexOf("c", NaN));
    console.log("str-incpos:", "abcabc".includes("c", 5), "abcabc".includes("a", 4), "abcabc".includes("c", 10), s.includes("", 9), s.includes("c", NaN));
    console.log("str-swew:", "abcabc".startsWith("abc", 3), "abcabc".startsWith("abc", 4), s.startsWith("", 10), s.startsWith("c", NaN), "abcabc".endsWith("bc", 4), "abcabc".endsWith("bc"), s.endsWith("c", NaN), s.endsWith("", -1));
  }
}

// — (the mikromail census): String.prototype.substr (Annex
// B.2.3 web-compat — lenient start/length clamps, no swap; the EHLO
// capability parse) + Date.prototype.toUTCString (RFC 7231
// imf-fixdate — every Date: header stamps with it; the UTC-only law
// makes it locale-free). Both twin-pinned.
{
  console.log("substr:", JSON.stringify("250-fixture\r\n250 HELP".substr(4)), "abcdef".substr(1), "abcdef".substr(-2), JSON.stringify("abcdef".substr(10)), "abcdef".substr(1, 3), "abcdef".substr(0, 99), "abcdef".substr(-99, 3), JSON.stringify("abcdef".substr(1, 0)), JSON.stringify("abc".substr(NaN, NaN)), JSON.stringify("abc".substr(undefined, undefined)));
  console.log("utcstring:", new Date(0).toUTCString(), new Date(-86400000).toUTCString(), new Date(1765459200000).toUTCString(), new Date(253402300799999).toUTCString());
}

// — (the wrapper remodel): `new String/Number/Boolean/Symbol(v)`
// mint real wrapper objects (spec) with a hidden \x01PRIMV slot; the
// primitive-kind prototypes carry the same slot; Object(v) boxes
// primitives; Boolean(v) stays ToBoolean; the tag law is the spec
// algorithm (user tags win, non-string tag ignored, builtin rows
// survive, own-tag carriers delete→[object Object]); generators tag
// [object Generator]/[object GeneratorFunction]; plain-call Err()
// constructs; Numbers carry their full constant faces; ToInteger-family
// NaN→+0 coerces uniformly; padStart/ToString(symbol) poisons throw.
{
  var b = new Boolean(false);
  console.log("wrap:", typeof b, b instanceof Boolean, b.valueOf(), Object.prototype.toString.call(b), new Number(5).toString(), Object(new String("x")) === Object(new String("x")), typeof new Boolean(true), Boolean(true));
  var w = Object(5);
  console.log("wrap2:", typeof w, w + 1, w.valueOf() === 5, w.constructor === Number, Object.prototype.toString.call(w));
  var s = Object(Symbol("x"));
  console.log("wrap3:", typeof s, s.constructor === Symbol, s.valueOf() === s, Object.prototype.toString.call(s));
  console.log("tag:", Object.prototype.toString.call([]), Object.prototype.toString.call({}), Object.prototype.toString.call(/x/), Object.prototype.toString.call(new Map()), Object.prototype.toString.call(JSON), Object.prototype.toString.call(function*(){}()), Object.prototype.toString.call(function*(){}));
  console.log("tag-del:", (function() { var p = Map.prototype; var d = Object.getOwnPropertyDescriptor(p, Symbol.toStringTag); delete p[Symbol.toStringTag]; var t = Object.prototype.toString.call(new Map()); Object.defineProperty(p, Symbol.toStringTag, d); return t + "/" + Object.prototype.toString.call(new Map()); })());
  console.log("err:", new Error("x") instanceof Error, Error("x") instanceof Error, TypeError("x") instanceof Error, typeof Error("x"));
  console.log("num:", Number.NaN !== Number.NaN, Number.POSITIVE_INFINITY, Number.NEGATIVE_INFINITY, Number.MAX_SAFE_INTEGER, String(Number.NaN));
  console.log("toint:", Number.prototype.toFixed(-0.1), (255).toString(2.9), "abc".charAt(-0.5) === "a", "abcabc".codePointAt(1.9), "ab".repeat(NaN), "abc".substring(1), "abc".slice(-0.5));
  console.log("pad:", "abc".padStart(5, ""), "abc".padStart(7, false), "abc".padEnd(7, 1), (function() { try { "abc".padStart(9, Symbol()); return "no"; } catch (e) { return e.constructor.name; } })());
  console.log("gpo:", Object.getPrototypeOf(1) === Number.prototype, Object.getPrototypeOf("s") === String.prototype, Object.getPrototypeOf(true) === Boolean.prototype, Object.getPrototypeOf(Symbol()) === Symbol.prototype, Object.getPrototypeOf([]) === Array.prototype, Object.getPrototypeOf(new Map()) === Map.prototype);
}
