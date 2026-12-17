// try/catch/finally/throw. Output must match test/exceptions.expected
// byte-for-byte.

// basic try/catch
try { throw new Error("boom"); } catch (e) { console.log("caught:", e.message); }

// catch param shadows outer binding
const shadow = "outer";
try { throw new Error("inner"); } catch (shadow) { console.log("shadow:", shadow.message); }
console.log("outer alive:", shadow);

// catch without a param
try { throw new TypeError("noparam"); } catch { console.log("caught-no-param"); }

// finally runs on the normal path
let order = "";
try { order += "t"; } finally { order += "f"; }
console.log("order:", order);

// finally runs on the exception path
order = "";
try { order += "t"; throw new Error("x"); } catch { order += "c"; } finally { order += "f"; }
console.log("order:", order);

// finally runs on return
function withFinally() { try { return "ret"; } finally { console.log("finally ran"); } }
console.log("withFinally:", withFinally());

// exception value in finally still sees the throw after finally
order = "";
try {
  try { throw new Error("inner"); } finally { order += "f"; }
  order += "unreachable";
} catch (e) {
  order += "c";
}
console.log("order:", order);

// throw through map callbacks across m_call_value boundaries
function throughMap() {
  try { [1].map(() => { throw new Error("in-map"); }); } catch (e) { return "caught-map:" + e.message; }
  return "not-caught";
}
console.log("throughMap:", throughMap());

// throw through forEach callbacks
function throughForEach() {
  try { [1].forEach(() => { throw new Error("in-each"); }); } catch (e) { return "caught-foreach:" + e.message; }
  return "not-caught";
}
console.log("throughForEach:", throughForEach());

// nested finallys run innermost-first
order = "";
try {
  try {
    try { throw new Error("deep"); } finally { order += "fi1"; }
  } finally { order += "fi2"; }
} catch { order += "c"; }
console.log("order:", order);

// engine errors are catchable: JSON syntax error
try { JSON.parse("{nope"); } catch (e) { console.log("json:", e.name, e instanceof SyntaxError, e instanceof Error); }

// instanceof checks across the family
try { null.x; } catch (e) { console.log("typeof-err:", e.name, e instanceof TypeError, e instanceof Error, e instanceof RangeError); }

// class ctor throws
class Boom { constructor() { throw new Error("ctor"); } }
try { new Boom(); } catch (e) { console.log("ctor:", e.message); }

// rethrow from catch
try {
  try { throw new Error("original"); } catch (e) { throw e; }
} catch (e) { console.log("rethrown:", e.message); }

// uncaught exceptions print to stderr and exit 1 — not exercised here
console.log("end");

// undeclared references throw at the execution point — catchable, per
// spec (never static rejects); typeof stays safe
try { console.log(neverMentioned); } catch (e) { console.log("dyn read:", e.name); }
function willNot() { return stillMissing; }
try { willNot(); } catch (e) { console.log("dyn fn read:", e.name); }
let dynRan = 0;
try { ghost = (dynRan = 7, 9); } catch (e) { console.log("dyn assign:", e.name, "rhs ran:", dynRan === 7); }
try { ghostC += 5; } catch (e) { console.log("dyn compound:", e.name); }
try { ++ghostP; } catch (e) { console.log("dyn prefix:", e.name); }
try { ghostP++; } catch (e) { console.log("dyn postfix:", e.name); }
console.log("dyn typeof safe:", typeof nowhereAtAll === "undefined");
