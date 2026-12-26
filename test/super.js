// super property access : [[HomeObject]]-based reads, writes,
// calls, accessors, compound assignment, and the runtime [[Prototype]]
// retarget — byte-compared against Node.

// base class: data member, accessor pair, method
class Base {
  constructor() { this.who = "base"; }
  greet() { return "hello from " + this.who; }
  get label() { return "label:" + this.who; }
  set label(v) { this.who = "set:" + v; }
}
class Derived extends Base {
  greet() { return "derived sees " + super.greet(); }
  shout() { return super.greet().toUpperCase(); }
}
console.log(new Derived().greet());
console.log(new Derived().shout());

// super call binds this to the instance, not to the parent
class Parent { constructor() { this.name = "parent-name"; } tag() { return "tag:" + this.name; } }
class Child extends Parent { tag() { return "child/" + super.tag(); } }
console.log(new Child().tag());

// super accessor reads and writes fire with receiver = the instance
class Acc { get v() { return "get-" + this._v; } set v(x) { this._v = "set-" + x; } }
class SubAcc extends Acc { get v() { return "sub(" + super.v + ")"; } set v(x) { super.v = x + "!"; } }
const sa = new SubAcc();
console.log(sa.v);
sa.v = "w";
console.log(sa._v);

// super in an instance field initializer (home = the ctor frame)
class FieldBase { who() { return "field-base"; } }
class FieldDerived extends FieldBase { who2 = super.who(); }
console.log(new FieldDerived().who2);

// super index read/write with a computed key
class KeyBase { constructor() { this.k1 = "K1"; this.k2 = "K2"; } }
class KeyDerived extends KeyBase {
  mix() { const pick = "k" + (1 + 1); const a = super[pick]; super[pick] = "CHANGED"; return a + "->" + super[pick]; }
}
console.log(new KeyDerived().mix());

// compound assignment and prefix/postfix updates through super
class NumBase { constructor() { this.n = 10; } }
class NumDerived extends NumBase {
  bump() { super.n += 5; return super.n; }
  bumpPre() { ++super.n; return super.n; }
  bumpPost() { const old = super.n++; return old + ":" + super.n; }
}
console.log(new NumDerived().bump());
console.log(new NumDerived().bumpPre());
console.log(new NumDerived().bumpPost());

// typeof super on a missing member
class MissBase {}
class MissDerived extends MissBase { has() { return typeof super.missing; } }
console.log(new MissDerived().has());

// a super call on a missing member: "x is not a function"
class MissCall extends MissBase { callIt() { try { super.nope(); return "no-throw"; } catch (e) { return "caught:" + e.constructor.name; } } }
console.log(new MissCall().callIt());

// static member super: reads the parent constructor's statics
class StaticBase { static answer() { return 42; } static get tag() { return "stat:" + this.name; } }
class StaticDerived extends StaticBase {
  static ask() { return super.answer(); }
  static tagIt() { return super.tag; }
}
console.log(StaticDerived.ask());
console.log(StaticDerived.tagIt());

// static accessor fires with the subclass as receiver
class ReBase { static get who() { return "rebound:" + this.name; } }
class ReChild extends ReBase {}
console.log(ReChild.who);

// object-literal method super (home = the literal; base = its proto)
const lit = { m() { return "m:" + super.helper(); } };
Object.setPrototypeOf(lit, { helper() { return "proto-helper"; } });
console.log(lit.m());

// super survives arrow nesting (home inherited)
class ArrowBase { who() { return "arrow-base"; } }
class ArrowDerived extends ArrowBase { m() { const q = () => super.who(); return q(); } }
console.log(new ArrowDerived().m());

// generator method can super-read
class GenBase { who() { return "gen-base"; } }
class GenDerived extends GenBase { *m() { yield super.who(); } }
console.log([...new GenDerived().m()]);

// deep chain: super skips the middle class (reads the grandparent)
class Grand { who() { return "grand"; } }
class Mid extends Grand {}
class Leaf extends Mid { who() { return "leaf+" + super.who(); } }
console.log(new Leaf().who());

// super read before super() in a derived ctor (TDZ ReferenceError)
class TdzBase {}
class TdzDerived extends TdzBase { constructor() { try { this.x = super.x; } catch (e) { console.log("tdz:", e.constructor.name); } super(); } }
new TdzDerived();

// private method + public super coexist
class PrivBase { who() { return "priv-base"; } }
class PrivDerived extends PrivBase {
  #label() { return "priv-label"; }
  pub() { return this.#label() + "/" + super.who(); }
}
console.log(new PrivDerived().pub());

// the runtime [[Prototype]] retarget of a constructor is honored through
// super (the static side: the base class's parent flips to the object)
const retargeted = { greet() { return "retargeted-greet"; } };
class ReBase2 {}
Object.setPrototypeOf(ReBase2, retargeted);
class ReChild2 extends ReBase2 { static m() { return super.greet(); } }
console.log(ReChild2.m());

// super.m?.() and super?. — optional call through a super reference
class OptBase { m() { return "opt-m"; } }
class OptDerived extends OptBase { m() { return super.m?.(); } }
class OptMissing extends OptBase { m() { return super.nope?.(); } }
console.log(new OptDerived().m());
console.log(new OptMissing().m());

// delete super.x is a ReferenceError
class DelBase { x = 1; }
class DelDerived extends DelBase { del() { try { delete super.x; return "no-throw"; } catch (e) { return "caught:" + e.constructor.name; } } }
console.log(new DelDerived().del());

// super.constructor resolves through the statics chain to the ctor
class CtorBase {}
class CtorDerived extends CtorBase { m() { return super.constructor === CtorBase ? "is-base" : "other"; } }
console.log(new CtorDerived().m());

// super write-through creates the data property on the receiver, not the base
class WtBase { constructor() { this._n = "base"; } }
class WtDerived extends WtBase { w() { super._n = "child-write"; return this._n; } }
console.log(new WtDerived().w());
