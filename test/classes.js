// Classes, new, instanceof, Error. Output must match test/classes.expected
// byte-for-byte.

class Point {
  constructor(x, y) {
    this.x = x;
    this.y = y;
  }
  norm() { return Math.sqrt(this.x * this.x + this.y * this.y); }
  static origin() { return new Point(0, 0); }
}
const p = new Point(3, 4);
console.log(p.x, p.y, p.norm());
console.log(p instanceof Point, {} instanceof Point, Point.static ? 1 : 0);
const zero = Point.origin();
console.log("origin:", zero.x, zero.y, zero instanceof Point);

// the esbuild shape: class expressions bound by var
var Shape = class {
  constructor(name) { this.name = name; }
  describe() { return `shape:${this.name}`; }
};
const s = new Shape("circle");
console.log(s.describe(), s instanceof Shape);

class Empty {}
console.log("empty ok:", new Empty() instanceof Empty);

// instance fields, in declaration order, before the constructor body
class WithFields {
  tag = "untagged";
  n = this.tag.length;
  constructor(label) { this.tag = label || this.tag; }
  show() { return `${this.n}:${this.tag}`; }
}
console.log("fields:", new WithFields("labeled").show(),
            new WithFields("").show());

// methods are shared through the prototype table, not copied
console.log(p.norm === new Point(5, 5).norm ? "shared-methods" : "copied?");
console.log(typeof Point.origin, typeof p.norm, typeof p.missing);

// the Error builtin: construct, shape, instanceof
const err = new Error("boom");
console.log(err.message, err.name, err instanceof Error);
console.log(Error("plain").message, typeof Error("plain"));

// constructor return rules: explicit objects win, primitives are ignored
class Shuttle {
  constructor(cap) {
    if (cap < 0) return { invalid: true };
    this.cap = cap;
    return 5;
  }
}
console.log(new Shuttle(-1).invalid, new Shuttle(8).cap,
            new Shuttle(8) instanceof Shuttle);
console.log(new (class { constructor() { return { forced: "yes" }; } })().forced);

// the bundle's own narrowing pattern
function errMessage(error) {
  return error instanceof Error ? error.message : "not-an-error";
}
console.log(errMessage(new Error("piko")), errMessage("plain-string"));

// plain functions construct too: `this` binds, object returns win
function Slot(n) { this.n = n; }
console.log("fn-ctor:", new Slot(41).n, new (function () { this.k = 2; })().k);
function Override() { return { w: 9 }; }
console.log("fn-override:", new Override().w);

// static blocks — run in source order, this = the class, see the class
class WithStatics {
  static count = 1;
  static { this.count = 10; }
  static mid = this.count + 1;
  static { this.total = this.count + this.mid; }
  static getTotal() { return this.total; }
}
console.log("statics:", WithStatics.count, WithStatics.mid, WithStatics.getTotal());
const Plain = class {
  static { this.opened = 42; }
};
console.log("ce statics:", Plain.opened);
class Decl { static { this.d = "decl"; } }
console.log("decl statics:", Decl.d);

// computed member names (spec): methods + statics evaluate at class
// creation in element order; a computed "constructor" is a plain method
// that owns the prototype slot; static "prototype" throws at definition
const ckey = "greet";
class Computed {
  [ckey]() { return "hi " + this.tag; }
  static ["version"]() { return 42; }
  ["literal"]() { return "lit"; }
  constructor() { this.tag = "C"; }
}
const ci = new Computed();
console.log("computed:", ci.greet(), Computed.version(), ci.literal());
const Box = class { ["m"]() {} };
console.log("computed names:", ci.greet.name === "greet" ? "named-from-key" : "no-name", Box.prototype.m.name);
const ctorKey = "constructor";
class ComputedCtor { [ctorKey]() { return "just-a-method"; } constructor() {} }
console.log("computed-ctor:", typeof ComputedCtor.prototype.constructor === "function", ComputedCtor.prototype.constructor.name);
class ComputedDerived extends Computed { [ckey]() { return "over-" + this.tag; } }
console.log("computed derived:", new ComputedDerived().greet());
let guardHit = "";
try { class BadStatic { static ["prototype"]() {} } } catch (e) { guardHit = e.name; }
console.log("static proto guard:", guardHit);
const readKey = "greet";
console.log("bracket reads the chain:", ci[readKey](), ci["literal"](), typeof ci["nope"]);
class AsyncComputed { async ["flatten"]() { return "flat"; } }
const ac = AsyncComputed.prototype.flatten;
console.log("async computed typeof:", typeof ac, ac.name);
class Numerics { [1]() { return "one"; } static [2 + 3]() { return "five"; } }
console.log("numeric keys:", new Numerics()[1](), Numerics[5](), typeof AsyncComputed.prototype.flatten);

// — class getters/setters: prototype accessors (instances read/write via
// the chain) and statics (writes route through their setters) —
class TempScale {
  constructor(c) { this.c = c; }
  get kelvin() { return this.c + 273.15; }
  set kelvin(k) { this.c = k - 273.15; }
  static get unit() { return "K"; }
  static set unit(v) { this.unitNote = v; }
}
const probe = new TempScale(0);
console.log("class getter:", probe.kelvin);
probe.kelvin = 373.15;
console.log("class setter:", probe.c);
console.log("class not own:", Object.hasOwn(probe, "kelvin"),
            "f" in probe);
TempScale.unit = "override routed";
console.log("class static:", TempScale.unitNote);
const dyn1 = "comp" + "uted";
class ComputedAcc {
  get [dyn1]() { return "inst"; }
  static get [dyn1 + "S"]() { return "static"; }
}
console.log("class computed acc:", new ComputedAcc().computed, ComputedAcc.computedS);
class AccThenMethod { get m() { return "get"; } m() { return "method"; } }
console.log("class method wins:", new AccThenMethod().m());
class MethodThenAcc { m() { return "method"; } get m() { return "get"; } }
console.log("class accessor wins:", new MethodThenAcc().m);
class WriteThroughAcc {
  set chase(v) { this.chased = v + 1; }
}
const wt = new WriteThroughAcc();
wt.chase = 9;
console.log("class write-through:", wt.chased, Object.hasOwn(wt, "chase") === false);

// — accessor function names brand per spec SetFunctionName —
class Brand {
  get temp() { return 1; }
  set temp(v) {}
  static get unit() { return "K"; }
}
console.log("inst get name:", Object.getOwnPropertyDescriptor(Brand.prototype, "temp").get.name);
console.log("inst set name:", Object.getOwnPropertyDescriptor(Brand.prototype, "temp").set.name);
console.log("static name:", Object.getOwnPropertyDescriptor(Brand, "unit").get.name);
const litBrand = { get k() { return 2; } };
console.log("literal name:", Object.getOwnPropertyDescriptor(litBrand, "k").get.name);
const dynB = "db" + "k2";
console.log("computed name:", Object.getOwnPropertyDescriptor({ get [dynB]() { return 3; } }, dynB).get.name);
console.log("class hop:", typeof Brand.hasOwnProperty === "function", Brand.hasOwnProperty("unit"));
console.log("class gOPN has static:", Object.getOwnPropertyNames(Brand).includes("unit"));
const defined = {};
Object.defineProperty(defined, "ro", { get: function () { return 9; } });
console.log("defineProperty brand:", Object.getOwnPropertyDescriptor(defined, "ro").get.name);

// — \uXXXX identifier escapes: an escaped keyword is a binding, never a keyword —
const KwEsc = class {
  bre\u0061k() { return 42; }
  st\u0061tic() { return "kw-as-name"; }
};
console.log("escaped member:", new KwEsc()["break"](), new KwEsc().static());
console.log("escaped key:", ({ c\u0061se: 1 }).case);

// — heritage is a LeftHandSideExpression: parens/arrows/calls parse;
// IsConstructor fails at class creation where V8's does —
try { const A = class extends (() => {}) {}; console.log("arrow heritage: no throw"); } catch (e) { console.log("arrow heritage:", e.name); }
try { const B = class extends 5 {}; console.log("literal heritage: no throw"); } catch (e) { console.log("literal heritage:", e.name); }
const NullBase = class extends null {};
console.log("extends null:", typeof NullBase);
function baseFactory() { return class {}; }
console.log("extends call:", new (class extends baseFactory() {})() !== undefined);

// — constructor identities across the model —
console.log("thrown ctor:", (() => { try { null.x; return "no"; } catch (e) { return e.constructor.name; } })());
console.log("error ctor:", new TypeError("m").constructor === TypeError);
console.log("builtin ctors:", new Set().constructor === Set, new Map().constructor === Map,
            "s".constructor === String, (5).constructor === Number, true.constructor === Boolean);
console.log("bool toString:", true.toString(), false.toString());
// — lexical super() from arrows: the captured function-environment tier —
var lcount = 0;
class LA { constructor() { lcount++; } }
class LB extends LA {
  constructor() {
    super();
    this.af = _ => super();   // legal to compile; the late call rebinds → throws
  }
}
var lb = new LB();
try { lb.af(); } catch (e) { console.log("late super:", e.constructor.name); }
console.log("late count:", lcount);  // 2: parent ran, then the double-bind threw
class LC extends LA {
  constructor() {
    ((_ => super())());       // iife arrow: binds this for the ctor
  }
}
var lc = new LC();
console.log("iife bound:", lc instanceof LC, "count:", lcount);
class LD extends LA {
  constructor() {
    var tag = "";
    const f = () => { try { super(); tag = "ok"; } catch (e) { tag = e.constructor.name; } };
    f();                      // the arrow binds this; the ctor's own then throws
    console.log("arrow-first:", tag);
    try { super(); } catch (e) { console.log("ctor-second:", e.constructor.name); }
  }
}
new LD();
console.log("pre-post count:", lcount);
class LE extends LA {
  constructor() {
    const g = () => this;     // created before super: reads the fresh binding
    super();
    console.log("arrow this fresh:", g() instanceof LE);
  }
}
new LE();
// TDZ text + double-super construct-order: V8 byte-parity
class LF extends LA { constructor() { try { this; } catch (e) { console.log("tdz:", e.message); } super(); } }
new LF();
class LG extends LA {
  constructor() {
    try { super(); } catch (e) {}
    try { super(); } catch (e) { console.log("double:", e.constructor.name); }
  }
}
new LG();
console.log("lg count:", lcount);   // 2: the second super() ran the parent, then threw
