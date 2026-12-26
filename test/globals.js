console.log(parseInt("42"), parseInt("  -17px"), parseInt("0x1f", 16), parseInt("0x1f"));
console.log(parseInt("zz"), parseInt("101", 2), parseInt(""), parseInt("7", 2));
console.log(parseInt("10", 36), parseInt("ff", 16), parseInt("100", 8));
console.log(parseFloat("3.25e2"), parseFloat("abc"), parseFloat("-2.5px"), parseFloat(".5"));
console.log(parseFloat("Infinity"), parseFloat("1e3"), parseFloat("0x10"));
console.log(Math.log(Math.E), Math.log(1), Math.log(1024) / Math.LN2);
console.log(Math.LN2 > 0.69 && Math.LN2 < 0.70);
let n = 1;
let m = (n, 2);
console.log(m);
const pair = [1, 2];
console.log(pair[0] + (pair[0], pair[1]));
let a = 1;
let b = (a++, a + 10);
console.log(a, b);

// Boolean / NaN / Infinity
console.log("boolean:", Boolean(1), Boolean(0), Boolean(""), Boolean("x"), Boolean(null), Boolean(undefined), Boolean(NaN), Boolean({}), Boolean([]), Boolean());
console.log("filter bool:", JSON.stringify([0, 1, "", "a", null, 2].filter(Boolean)));
console.log("NaN:", typeof NaN, Number.isNaN(NaN), NaN === NaN);
console.log("Infinity:", Infinity, -Infinity, 1 / Infinity);

// — tla: top-level await unwraps inline (module async context) —
console.log("tla num:", await 1);
console.log("tla promise:", await Promise.resolve(7));
try { await Promise.reject(new Error("nope")); } catch (e) {
    console.log("tla rej caught:", e.message);
}
// — instanceof: container instances answer their ctors —
console.log("inst arr:", [] instanceof Array);
console.log("inst set/map:", new Set() instanceof Set, new WeakSet() instanceof WeakSet,
    new Map() instanceof Map, new WeakMap() instanceof WeakMap);
console.log("inst promise:", Promise.resolve(1) instanceof Promise);
console.log("inst negative:", [] instanceof Set, new Set() instanceof Map);
try { 1 instanceof 42; } catch (e) { console.log("inst noncall:", e.constructor.name); }
console.log("inst ctor:", Array.prototype.constructor === Array,
    [].push === Array.prototype.push);
// — WeakMap —
const wmk = { a: 1 };
const wmv = new WeakMap();
console.log("wm chain:", wmv.set(wmk, "v") === wmv, wmv.get(wmk), wmv.has(wmk));
console.log("wm miss:", wmv.get({}), wmv.delete(wmk), wmv.has(wmk));
const wmpairs = new WeakMap([[wmk, "one"], [[1], "two"]]);
console.log("wm pairs:", wmpairs.get(wmk), wmpairs.get([1]));
try { wmv.set("str", 1); } catch (e) { console.log("wm bad key:", e.constructor.name); }
console.log("wm no size:", wmpairs.size, wmpairs.constructor === WeakMap);
// — globalThis —
console.log("gt:", typeof globalThis, globalThis.globalThis === globalThis,
    globalThis.WeakMap === WeakMap, globalThis.JSON.stringify({ a: 1 }));
// — Number statics (exact faces; MAX/MIN_SAFE_INTEGER, EPSILON present) —
console.log("num statics:", Number.MAX_VALUE === 1.7976931348623157e308,
    Number.MIN_VALUE === 5e-324,
    Number.MAX_SAFE_INTEGER, Number.MIN_SAFE_INTEGER, Number.EPSILON);
console.log("num in:", "MAX_VALUE" in Number, "abs" in Math, "a" in { a: 1 });
// — Number.prototype.toFixed: exact-binary rounding, ties away from zero —
console.log("tf ties:", (2.5).toFixed(0), (-2.5).toFixed(0), (0.5).toFixed(0),
    (1.5).toFixed(0), (8.5).toFixed(0), (1.25).toFixed(1), (-1.25).toFixed(1));
console.log("tf exact:", (2.675).toFixed(2), (1.005).toFixed(2), (0.045).toFixed(2));
console.log("tf carry:", (9.5).toFixed(0), (99.99).toFixed(1), (9.99).toFixed(1),
    (0.99).toFixed(1), (-9.5).toFixed(0));
console.log("tf plain:", (1).toFixed(5), (12.3).toFixed(), (NaN).toFixed(2),
    (Infinity).toFixed(1), (1e21).toFixed(2));
try { (1).toFixed(101); } catch (e) { console.log(" Err:", e.constructor.name); }
// — Number receivers via parens and plain propagation —
console.log("num recv:", (255).toString(16), (5).toString(2), (0).toString(),
    12 .toString(36), (5).constructor === Number);
// — computed keys ToPropertyKey over arbitrary values —
console.log("tpk:", ({ [null]: 1 })["null"], ({ [undefined]: 2 })["undefined"],
    ({ [1e5]: 3 })["100000"], ({ [[1, 2]]: 5 })["1,2"], ({ [{}]: 6 })["[object Object]"]);
// — delete value positions and parenthesized references —
var delObj = { a: 1 };
console.log("del vals:", delete true, delete 0, delete typeof 1, delete (delObj.a),
    typeof delObj.a);
// — typeof through parens stays reference-safe —
console.log("typeof paren:", typeof (xyz2), typeof ((xyz3)), typeof (gpBound));
var gpBound = 3;
// — string line-continuation escapes produce nothing —
var lc1 = "a\
b";
var lc2 = `x\
y`;
console.log("linecont:", lc1 === "ab", lc2 === "xy", "a\
b".length);
// — static constructor(){} is a valid static method, distinct from the ctor —
var SCls = class { static constructor() { return "staticCtor"; } constructor() { this.a = 1; } };
console.log("static ctor:", SCls.hasOwnProperty("constructor"),
    SCls.prototype.hasOwnProperty("constructor"),
    SCls.prototype.constructor !== SCls.constructor, SCls.constructor());
// — escaped keyword names are plain identifiers in object literals and class bodies —
var EKls = class { v\u006fr() { return 8; } };
console.log("esc kw members:", ({ se\u0074() { return 7; } }).set(), new EKls().vor());
// — deferred parameter defaults see the arguments binding —
console.log("def args:", (function(a = arguments[1]) { return a; })(undefined, 9));
console.log("def later:", (function(a, b = a) { return b; })(4));
// — void operator and typeof-void reference safety —
console.log("void:", void 0, typeof void 0, typeof typeof void 0, void "x" === undefined);
// — number literal terminal dot: 1..toFixed and 1.["toFixed"] —
console.log("numdot:", 1..toFixed(2), 1.["toFixed"](5), (1)["toFixed"](2), 1.5.toFixed(1), 12 .toString(36));
// — Boolean receiver methods —
console.log("bool recv:", false["toString"](), new Boolean(true).toString(), (true).toString(),
    false.toString(), true["constructor"] === Boolean);
// — exponentiation: prefix-update operands are spec-legal —
console.log("pow update:", (function() { var b = 4; return [--b ** 2, ++b ** 2, b++ ** 2]; })());
// — contextual keyword `of` divides, never starts a regex —
console.log("of div:", (function() { var instance = 60, of = 6, g = 2; return instance/of/g; })());
// — ctor-called RegExp resolves the methods proto (exec/test) —
console.log("re ctor:", typeof RegExp("0").exec, RegExp("0").exec("a0b")[0], RegExp("0").test("0"),
    typeof new RegExp("a+").exec, new RegExp("a+").exec("baa")[0]);
// — the __proto__ intrinsic accessor faces —
var FNpp = function () {};
var objpp = { __proto__: FNpp };
console.log("pp lit:", objpp.__proto__ === FNpp, Object.getPrototypeOf(objpp).name !== "__proto__");
var objpq = { "__proto__": FNpp };
console.log("pp quoted:", objpq.__proto__ === FNpp);
var objps = {};
objps.__proto__ = FNpp; var objpt = {}; objpt.__proto__ = 5; var objpu = {}; objpu.__proto__ = "s";
console.log("pp set:", objps.__proto__ === FNpp, Object.keys(objpt).length === 0, Object.keys(objpu).length === 0);
console.log("pp chain:", (function() { var o = { __proto__: { inherited: 42 } }; return [o.inherited, o.__proto__ !== null]; })());
// — AggregateError (V8-24 shape: call-form constructs too; errors mandatory) —
var agg1 = new AggregateError([1, 2], "m");
console.log("agg:", agg1.name, agg1.message, JSON.stringify(agg1.errors), agg1 instanceof Error, agg1 instanceof AggregateError);
console.log("agg nonew:", (function() { var c = AggregateError([1], "m2"); return [c.name, c.message, JSON.stringify(c.errors), c instanceof AggregateError]; })());
console.log("agg iter:", JSON.stringify(new AggregateError(new Set(["x", "y"])).errors));
try { new AggregateError(5); } catch (e) { console.log(" Err:", e.constructor.name, e.message); }
try { new AggregateError(); } catch (e) { console.log(" Err2:", e.constructor.name, e.message); }
class AggSub extends AggregateError {} console.log("agg sub:", (new AggSub([3], "sm")) instanceof AggSub, JSON.stringify((new AggSub([3])).errors));
// — identity escapes; octal/8/9 rejects are strict-mode SyntaxErrors —
console.log("id esc:", "a\qb" === "aqb", "\-".length, "\ä" === "ä", "\0".charCodeAt(0) === 0, "\0a".length);
// — Object.setPrototypeOf: primitives no-op; fn targets reparent live —
console.log("spo nop:", Object.setPrototypeOf("p", {}) === "p");
try { Object.setPrototypeOf({}, null); } catch (e) { console.log(" Err."); }
var Q1 = {}; Object.setPrototypeOf(Q1, { z: 9 });
console.log("spo obj:", Q1.z, Object.getPrototypeOf(Q1) !== null);
try { Object.setPrototypeOf({}, 5); } catch (e) { console.log(" Err2:", e.message); }
class RepC extends Object { constructor() { var ca; try { super(0); } catch (err) { ca = err; } console.log("reparented super:", typeof ca, ca && ca.constructor.name); } }
Object.setPrototypeOf(RepC, parseInt);
try { new RepC(); } catch (_) {}
// — RegExp: full coercion surface, undefined-absent, real-regex re-wrap —
console.log("re-coerce:", new RegExp(5).source, new RegExp(true).source, new RegExp({a:1}).source, new RegExp([1,2]).source);
console.log("re-absent:", new RegExp(undefined).source, new RegExp().source, new RegExp("x", undefined).flags);
var reWrap = /ab+c/gi;
console.log("re-wrap:", new RegExp(reWrap).source, new RegExp(reWrap).flags);
try { new RegExp("x", "5"); } catch (e) { console.log(" Err3:", e.name, e.message); }
class SubR extends RegExp {}
console.log("re-sub:", (new SubR()) instanceof SubR, (new SubR()).source, (new SubR("a+")).source);
