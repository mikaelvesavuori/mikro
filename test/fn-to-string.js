// Function.prototype.toString — the spec law: closures
// print the source slice they were compiled from (comments, multiline,
// ASI and nested expressions preserved verbatim); natives and bound
// trampolines print the `[native code]` shapes; the receiver must be a
// function. Two out-of-profile deviations are kept out of this file on purpose:
// `.length` is absent on functions (out-of-profile, unwired) and named class
// expressions in operand position are the
// documented /deviation-#32 miscompile (probes bind them to
// consts first). Pinned byte-true vs the Node 26 oracle.
function decl() {
  return 7;
}
const expr = function named() { return 8; };
const arrow = () => 9;
const asyncFn = async function aFn() { return 10; };
const genFn = function* gFn() { yield 11; };
const shorthand = { m() { return 12; } }.m;
const computed = { ["comp"]: function compNamed() { return 13; } }["comp"];
const obj = {
  get x() { return 14; },
  set x(v) {},
  *g() { yield 15; },
  async a() {},
};
class Plain { m() { return 16; } s() {} static sm() {} }
class WithGet { get x() { return 17; } static get sx() { return 18; } }
class WithArrowField { f = () => 19; }
console.log("decl        :", decl.toString());
console.log("expr        :", expr.toString());
console.log("arrow       :", arrow.toString());
console.log("async       :", asyncFn.toString());
console.log("generator   :", genFn.toString());
console.log("shorthand   :", shorthand.toString());
console.log("computed    :", computed.toString());
console.log("obj getter  :", Object.getOwnPropertyDescriptor(obj, "x").get.toString());
console.log("obj setter  :", Object.getOwnPropertyDescriptor(obj, "x").set.toString());
console.log("obj *gen    :", obj.g.toString());
console.log("obj async   :", obj.a.toString());
console.log("method      :", Plain.prototype.m.toString());
console.log("no-semi     :", Plain.prototype.s.toString());
console.log("static      :", Plain.sm.toString());
console.log("class-get   :", Object.getOwnPropertyDescriptor(WithGet.prototype, "x").get.toString());
console.log("class-sget  :", Object.getOwnPropertyDescriptor(WithGet, "sx").get.toString());
console.log("identity    :", decl.toString === decl.toString);
console.log("name        :", decl.toString.name === "toString");
console.log("class decl  :", Plain.toString());
console.log("async arrow :", (async function f2(x) { return x; }).toString());
console.log("bound       :", decl.bind(null).toString());
console.log("native      :", Math.max.toString());
console.log("native ident:", Math.max.toString === Math.max.toString);
console.log("field arrow :", new WithArrowField().f.toString());
console.log("bound err   :", boundErr());
function boundErr() {
  try { decl.toString.bind({}).call(); return "no throw"; }
  catch (e) { return e.constructor.name + "|" + e.message; }
}
const paren = (() => 20);
console.log("paren       :", paren.toString());
console.log("nested      :", ((() => () => 21)()).toString());
