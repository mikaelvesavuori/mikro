// Per-evaluation private-name brands (deviations §32):
// every evaluation of a class mints
// fresh brands, so two evaluations of one class expression can never
// touch each other's private slots — instances, statics, accessors,
// methods, `#x in o`, and bound methods included. Byte-compared
// against Node.

// class factory: two evaluations of the same expression
function make() {
  return class C {
    #x = "x";
    read() { return this.#x; }
    set x(v) { this.#x = v; }
    get x() { return this.#x; }
    static probe(o) { return #x in o; }
    static readIt(o) { return o.#x; }
  };
}
const A = make(), B = make();
const a = new A(), b = new B();
console.log(a.read(), b.read());
console.log("x in a/b (A/B):", A.probe(a), A.probe(b), B.probe(a), B.probe(b));
try { console.log(A.readIt(b)); console.log("LEAK"); } catch (e) { console.log("static brands hold:", e.constructor.name); }
try { console.log(B.readIt(a)); console.log("LEAK"); } catch (e) { console.log("static brands hold:", e.constructor.name); }
const adesc = Object.getOwnPropertyDescriptor(A.prototype, "x");
try { adesc.get.call(b); console.log("LEAK get"); } catch (e) { console.log("getter brands hold:", e.constructor.name); }
try { adesc.set.call(b, "y"); console.log("LEAK set"); } catch (e) { console.log("setter brands hold:", e.constructor.name); }
const g = a.read.bind(b);
try { console.log(g()); console.log("LEAK bind"); } catch (e) { console.log("bound brands hold:", e.constructor.name); }

// static private field + method + accessor: per evaluation
function makeStatic() {
  return class S {
    static #secret;
    static init(v) { this.#secret = v; }
    static peek() { return this.#secret; }
  };
}
const S1 = makeStatic(), S2 = makeStatic();
S1.init("s1");
S2.init("s2");
console.log(S1.peek(), S2.peek());
try { S1.peek.call(S2); console.log("LEAK static accessor"); } catch (e) { console.log("static accessor brands hold:", e.constructor.name); }

// a class evaluated fresh per loop iteration mints fresh brands
for (let i = 0; i < 2; i++) {
  const C = class {
    #n = i;
    read() { return this.#n; }
    has(o) { return #n in o; }
  };
  const inst = new C();
  console.log("iter", i, ":", inst.read(), inst.has(inst), inst.has(new (class {})()));
}

// nested class lexically inside the declaring class's body sees the
// outer private name (lexical scope), and the brand check still applies
// — across two evaluations of the outer class the check must throw
function makeOuter() {
  return class Outer {
    #title = "outer";
    makeInner() {
      return class {
        readFrom(o) { return o.#title; }
      };
    }
  };
}
const OuterF1 = makeOuter();
const OuterF2 = makeOuter();
const o1 = new OuterF1();
const Inner = o1.makeInner();
const inner = new Inner();
console.log("lexical read on own evaluation:", inner.readFrom(o1));
const o1again = new OuterF1();
console.log("lexical read, same evaluation instance:", inner.readFrom(o1again));
try { console.log(inner.readFrom(new OuterF2())); console.log("LEAK cross-eval"); } catch (e) { console.log("brands hold (cross evaluation):", e.constructor.name); }

// same-source-site classes in an array: distinct brands each evaluation
const pair = [class { #v = "one"; get() { return this.#v; } }, class { #v = "two"; get() { return this.#v; } }];
console.log(pair[0].prototype.get.call(new pair[0]()));
try { pair[0].prototype.get.call(new pair[1]()); console.log("LEAK array"); } catch (e) { console.log("brands hold (array factory):", e.constructor.name); }

// subclass of a per-evaluation class: the derived instance carries the
// evaluation's brand chain
class Base {
  #n = 100;
  read() { return this.#n; }
}
class Derived extends Base {}
const d = new Derived();
console.log("derived read:", d.read());

// plain unrelated object is never detected by the brand check, and a
// non-object operand throws
console.log(A.probe({}), A.probe(Object.create(null)));
try { A.probe(1); console.log("LEAK in"); } catch (e) { console.log("in on non-object:", e.constructor.name); }

// instance accessors (get/set halves) mint one slot per evaluation
function makeAccessor() {
  return class Acc {
    get #v() { return "a"; }
    set #v(v) { console.log("set", v); }
    go() { this.#v = 1; return this.#v; }
  };
}
console.log(new (makeAccessor())().go(), new (makeAccessor())().go());
