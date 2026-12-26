// Private class elements: fields, methods, accessors,
// statics and the `#x in o` brand check — byte-compared against Node.

class Counter {
  #count = 0;
  #tag = "counter";
  #increment() { this.#count += 1; return this.#count; }
  get val() { return this.#count; }
  set val(v) { this.#count = v; }
  tick() { return this.#increment() + ":" + this.#tag; }
}
const c = new Counter();
console.log(c.tick());
console.log(c.tick());
console.log(c.val);
c.val = 41;
console.log(c.val, c.tick());

// brand checks: `#x in obj` is true only for instances of the
// declaring class (and its subclasses)
class HasX {
  #x = 1;
  has(o) { return #x in o; }
}
const hx = new HasX();
console.log(hx.has(hx), hx.has({}), hx.has(Object.create(null)));
class Sub extends HasX {}
console.log(hx.has(new Sub()));

// static private members: field, method and accessor pair
class Registry {
  static #entries = 0;
  static #mk(n) { return "made:" + n; }
  static get #acc() { return "acc:" + Registry.#entries; }
  static set #acc(v) { Registry.#entries = v; }
  static make(n) { return Registry.#mk(n); }
  static setEntries(v) { Registry.#acc = v; return Registry.#acc; }
  static describe() { return Registry.#entries + ":" + Registry.#mk("x"); }
}
console.log(Registry.make("a"));
console.log(Registry.describe());
console.log(Registry.setEntries(7));
console.log(Registry.describe());

// instance accessors (get/set pair) merged on one hidden slot
class Pair {
  get #secret() { return "get"; }
  set #secret(v) { console.log("set", v); }
  go() { this.#secret = 5; return this.#secret; }
}
console.log(new Pair().go());

// subclass reads the base's private elements through the brand chain
class Base {
  #n = 100;
  read() { return this.#n; }
}
class Derived extends Base {
  #own = "d";
  mine() { return this.#own; }
}
const d = new Derived();
console.log(d.read(), d.mine());

// two classes declaring the same private name own distinct slots
class A { #x = "a"; read() { return this.#x; } }
class B { #x = "b"; read() { return this.#x; } }
console.log(new A().read(), new B().read());

// private names work in generators and async methods
class Gen {
  *#range() { yield 1; yield 2; }
  drain() { const it = this.#range(); return it.next().value + it.next().value; }
}
console.log(new Gen().drain());

// compound assignment and postfix update on private fields
class Ops {
  #n = 10;
  bump() { return this.#n++ + ":" + (this.#n += 5) + ":" + (this.#n -= 1); }
}
console.log(new Ops().bump());
