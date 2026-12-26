// Functions: hoisting, parameters, recursion, and closures. Output must
// match test/func.expected byte-for-byte; `make test` enforces it.

// hoisting: callable before the textual declaration
console.log("hoisted:", give(2));          // hoisted: 4
function give(n) { return n * 2; }

// parameters: extras dropped, missing padded — per spec
function add(a, b) { return a + b; }
console.log("add:", add(2, 3));            // 5
function just(a) { return a; }
console.log("arity:", just(), just(1, 2, 3));  // arity: undefined 1

// recursion
function fact(n) { if (n <= 1) return 1; return n * fact(n - 1); }
console.log("fact:", fact(5));             // 120
function fib(n) { if (n < 2) return n; return fib(n - 1) + fib(n - 2); }
console.log("fib:", fib(10));              // 55

// mutual recursion (both hoisted before any body compiles)
function even(n) { if (n === 0) return true; return odd(n - 1); }
function odd(n) { if (n === 0) return false; return even(n - 1); }
console.log("even:", even(10), odd(3));    // true true

// closures capture variables, not values: mutation is shared
let counter = 0;
function tick() { counter += 1; return counter; }
tick();
tick();
console.log("counter:", tick());           // 3

// returned closures outlive their frame: cells close on return
function makeCounter() {
  let c = 0;
  function step() { c += 1; return c; }
  return step;
}
const next = makeCounter();
next();
next();
console.log("factory:", next());           // 3

// two counters are independent — each frame creates its own cells
const nx = makeCounter();
const ny = makeCounter();
nx(); nx(); nx();
ny();
console.log("independent:", nx(), ny());   // 4 2

// upvalue chains across two nesting levels
function outer() {
  let g = 100;
  function mid() {
    function inner() { g += 1; return g; }
    return inner;
  }
  return mid();
}
const bump = outer();
bump();
console.log("deep:", bump());              // 102

// functions inside blocks and loops; calls as expressions
function apply(fn, v) { return fn(v); }
function triple(x) { return x * 3; }
console.log("higher-order:", apply(triple, 5));     // 15
{
  function scoped() { return "block"; }
  console.log(scoped());
}
let i = 0;
while (i < 2) {
  function perIter() { return i; }
  console.log("per-iter", perIter());
  i += 1;
}

// strings/numbers/booleans as arguments; implicit undefined return
function log2(msg, n) { console.log(msg, n); }
log2("curried-ish", add(1, 2) + fact(3));  // curried-ish 9
function noReturn() { }
console.log("void:", noReturn());          // void: undefined
console.log("fn value:", triple);          // fn value: [Function: triple]

// spec redeclaration order: var-, function- and param-kinds redeclare
// legally (one binding, textual sites assign); let/const/class colliding
// stays an early error (exercised in patterns.js and classes.js)
var redecl = 1;
var redecl = redecl + 1, redecl = redecl * 10;
console.log("var redecl:", redecl);
function sameNameFn() { return 1; }
function sameNameFn() { return 2; }
console.log("fn redecl:", sameNameFn());
var varThenFn = "v";
function varThenFn() { return "f"; }
console.log("var then fn:", typeof varThenFn);
function fnThenVar() { return "f2"; }
fnThenVar = 7;
console.log("fn then var assign:", fnThenVar);
function paramRedecl(x) { var x = x * 2; return x; }
console.log("param+var:", paramRedecl(21));
function paramFn(a) { function a() { return "shadowed"; } return typeof a === "function" ? a() : "plain"; }
console.log("param+fn:", paramFn(0));
const multi = () => { var s = 1; var s = s + 1; return s; };
console.log("nested var redecl:", multi());

// trailing commas in parameter lists (ES2017)
function tc(a, b) { return a + b; }
console.log("trailing comma:", tc(2, 3));
const tcArrow = (x, y) => x * y;
console.log("arrow trailing comma:", tcArrow(4, 5));

// strict-mode `arguments`: unmapped, actual arguments, no callee
function argsBasic() { return arguments.length + ":" + arguments[0] + ":" + arguments[2]; }
console.log("args basic:", argsBasic("a", "b", "c"));
console.log("args extra:", argsBasic(1, 2, 3, 4, 5));
function argsShort(x) { return [arguments.length, x].join("|"); }
console.log("args short:", argsShort());
function argsMutate() { arguments[0] = "set"; return arguments[0] + "/" + arguments.length; }
console.log("args mutate:", argsMutate("orig"));
function argsOuter() { return () => arguments.length + ":" + arguments[1]; }
console.log("args arrow inherits:", argsOuter("x", "y")());
function argsStable() { return arguments === arguments; }
console.log("args stable:", argsStable());
function argsRest(a, ...r) { return arguments.length + ":" + r.length + ":" + arguments[3]; }
console.log("args rest:", argsRest(1, 2, 3, 4));
const argsExpr = function () { return arguments.length; };
console.log("args expr:", argsExpr(7, 8));
const argsMethod = { m() { return arguments[0]; } };
console.log("args method:", argsMethod.m("mm"));
function argsPlain(x) { return x * 2; }
console.log("args unused ok:", argsPlain(21));
console.log("args keys:", JSON.stringify(Object.keys((function() { return arguments; })("a", "b")).filter(k => k !== "length" && k !== "callee")));

// trailing commas in call arguments (ES2017) — same family as params
function trailing() { return arguments.length; }
console.log("call trailing:", trailing(1, 2), trailing(1), trailing());
const trailingObj = { m(a, b) { return a + b; } };
console.log("method call trailing:", trailingObj.m(4, 5));


// — spec-shaped call spreads: any position, any count, trailing commas —
function spreadSink() {
    const out = [];
    for (let i = 0; i < arguments.length; i++) out.push(arguments[i]);
    return out.join("|");
}
const spa = [1, 2];
const spb = [7, 8];
console.log("multi spread:", spreadSink(42, ...spa, 9, ...spb, 10));
console.log("spread first:", spreadSink(...spa, 3));
console.log("spread str:", spreadSink(..."ab", "c"));
console.log("spread set:", spreadSink(...new Set([5, 6])));
console.log("spread trailing comma:", spreadSink(...spa));
console.log("direct sink:", spreadSink(1, 2, 3));
