// The strict-universe reserved-word law — pinned byte-true
// against the Node 26 oracle. mikro is a strict-universe runtime;
// reserved words as bindings are a hard static error (covered by the
// engine's binding law and the --check lane; parse-time refusals
// cannot be pinned in-process — the pin covers the in-process laws).
//
// All rows pin the error class or the value, byte-identical to node.

// — contextuals stay legal identifiers
const get = 5, set = 6, of = 7, as = 8, from = 9;
console.log("contextual:", get, set, of, as, from);
const f = (g, s, o, a, r) => [g, s, o, a, r];
console.log("contextual-params:", JSON.stringify(f(1, 2, 3, 4, 5)));
const of2 = (o) => o * 2;
console.log("contextual-fn:", of2(21));

// — eval/arguments as reads resolve normally
function f3() { return typeof arguments; }
console.log("fn arguments typeof:", f3());
function f4() { return arguments.length; }
console.log("fn arguments length:", f4(1, 2, 3));
function f5(...args) { return args.length + arguments.length; }
console.log("fn rest + arguments:", f5(1, 2));

// — reserved words as property names are fine
const o4 = { static: 1, yield: 2, import: 3, await: 4, eval: 5 };
console.log("props:", o4.static, o4.yield, o4.import, o4.await, o4.eval);
console.log("member:", o4["in"], o4["debugger"], o4["enum"], o4["with"]);
const o5 = { static: 9, constructor: 8 };
console.log("static member:", o5.static, o5.constructor);

// — the method-name contextual law
class C4 { static() { return 1; } }
console.log("instance static method:", C4.prototype.static());
class C5 { static foo() { return 2; } }
console.log("static class method:", C5.foo());

// — reserved words after member access are fine
console.log("member-reads:", o4.static, o4.yield, o4.import, o4.await);
