class Base {
  constructor(name) { this.name = name; this.baseInit = true; }
  greet() { return "base:" + this.name; }
  static make(n) { return new Base(n); }
}
class Derived extends Base {
  constructor(name, extra) {
    super(name);
    this.extra = extra;
  }
  greet() { return "derived:" + this.name; }
}
const d = new Derived("ada", 7);
console.log("greet:", d.greet());
console.log("name:", d.name, "extra:", d.extra, "baseInit:", d.baseInit);
console.log("instanceof derived:", d instanceof Derived);
console.log("instanceof base:", d instanceof Base);
console.log("instanceof error:", d instanceof Error);

class Implicit extends Base {}
const i2 = new Implicit("implicit");
console.log("implicit name:", i2.name, "instanceof:", i2 instanceof Base, i2 instanceof Implicit);

class WithField extends Base {
  total = 41 + 1;
  label = this.name + "!";
}
const wf = new WithField("lara");
console.log("field total:", wf.total, "label:", wf.label);

class ErrorSub extends Error {
  constructor(message) {
    super(message);
    this.name = "ErrorSub";
    this.cause = { statusCode: 400 };
  }
}
const e = new ErrorSub("broken");
console.log("error name:", e.name, "message:", e.message);
console.log("error instanceof sub:", e instanceof ErrorSub, "instanceof Error:", e instanceof Error);
console.log("error cause:", JSON.stringify(e.cause));
try {
  throw new ErrorSub("boom");
} catch (err) {
  console.log("caught:", err instanceof ErrorSub, err instanceof Error, err.message);
}

class EmptyError extends Error {}
const ee = new EmptyError();
console.log("empty error instanceof:", ee instanceof EmptyError, ee instanceof Error, "name:", ee.name);

class Twin extends Base { constructor() { super("single"); console.log("twin this ok:", this.name); } }
new Twin();

const NamedCE = class _Inner extends Error {
  constructor() { super("nce"); }
  probe() { return _Inner === NamedCE; }
};
console.log("named ce:", typeof _Inner, new NamedCE().probe(), new NamedCE() instanceof Error);

function throwingCtor() {
  class BaseThrower { constructor() { throw new ErrorSub("parent blew up"); } }
  class ChildThrows extends BaseThrower {}
  try { new ChildThrows(); console.log("ERROR: no throw"); }
  catch (err) { console.log("parent throw caught:", err instanceof ErrorSub); }
}
throwingCtor();

class RetObj extends Base {
  constructor() { super("ret"); return { custom: true }; }
}
console.log("explicit object return:", JSON.stringify(new RetObj()));

class FallOffBase extends Base { constructor() { super("falloff"); } }
const fo = new FallOffBase();
console.log("falloff:", fo.name, fo instanceof FallOffBase);
