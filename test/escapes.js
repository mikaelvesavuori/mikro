// — escaped IdentifierName at property positions (reserved words legal) —
const obj = { \u0063onst: 42, def\u{61}ult: 7, i\u006e: 9, \u{69}f: 11, cla\u0073s: 13, \u006eull: 15 };
console.log("esc keys:", obj.const, obj.default, obj.in, obj.if, obj.class, obj.null);
console.log("esc member read:", obj.\u0063onst, obj.\u0064efault, obj.\u0069f);
const methods = { \u0064o() { return "do"; }, \u0067et() { return "get"; }, \u0073et() { return "set"; } };
console.log("esc methods:", methods.do(), methods.get(), methods.set());
class C { \u0064o() { return 1; } \u0067et() { return 2; } }
console.log("esc class:", new C().do(), new C().get);
class D extends Object { \u0069nstanceof() { return 4; } }
console.log("extends kw member:", typeof new D().instanceof);
var \u0061sc = "escaped-name";
console.log("escaped binding:", asc);
// — spec WhiteSpace: VT/FF around operators, NBSP between tokens —
let x1 = 1; x1
+=
2;
let x2 = 2; x2
*=
3;
let x3 = 8; x3
/=
2;
let x4 = 3; x4
-=
1;
console.log("ws compound:", x1, x2, x3, x4);
var nbspvar = 5;
nbspvar += 1;
console.log("nbsp ws:", nbspvar);
// — UTF-16 tier pins: unit truths, lone surrogates, code-point iteration —
const loneHi = "\uD800";
console.log("lone len:", loneHi.length);
console.log("loneHi+a len:", (loneHi + "a").length);
const pairHi = "\uD83D", pairLo = "\uDE00";
console.log("pair join:", pairHi + pairLo === "😀");
console.log("astral len:", "😀".length, "a😀c".length);
console.log("astral charCodeAt:", "a😀c".charCodeAt(1).toString(16), "a😀c".charCodeAt(2).toString(16));
console.log("braces lone:", "\u{D800}".length, "\u{1F600}" === "😀");
console.log("lone pair seq:", "\uD800\uD800".length);
console.log("json lone:", JSON.stringify("\uD800"));
console.log("json lone parse:", JSON.parse('"\\ud800"').length);
console.log("jsonPair parse:", JSON.parse('"\\ud83d\\ude00"') === "😀");
const cps = [];
for (const ch of "a😀c") cps.push(ch);
console.log("forof cps:", cps.length, cps[1] === "😀");
console.log("spread cps:", [..."a😀c"].length, [..."a\uD800c"].length);
console.log("from cps:", Array.from("a😀c").length);
console.log("split units:", "a😀c".split("").length);
console.log("aggErr str:", new AggregateError("ab").errors.join("|"));
console.log("aggErr astral:", new AggregateError("a😀c").errors.length);
console.log("getindex unit:", "a😀c"[1] === pairHi, "a😀c"[2] === pairLo);
console.log("unit spread-obj:", {..."😀"}[0] === pairHi, {..."😀"}[1] === pairLo);
console.log("encURI pair:", encodeURIComponent("😀"), encodeURIComponent("ä"));
