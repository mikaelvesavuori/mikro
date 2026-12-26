// Function expressions, arrows (lexical this), method shorthand, defaults,
// break/continue. Output must match test/fnexpr.expected byte-for-byte.

const add = function(a, b) { return a + b; };
console.log("expr:", add(2, 3));
const sq = (n) => { return n * n; };
console.log("astmt:", sq(4));
const dbl = n => n * 2;
console.log("aexp:", dbl(21));
const zero = () => 0;
console.log("zero:", zero());

const def = (a, b = 10, c = a + 1) => a + b + c;
console.log("def1:", def(2));
console.log("def2:", def(1, 2, 3));

const iife = (function() { return 7; })();
console.log("iife:", iife);
console.log("iaiife:", (() => 9)());

const ops = [ (a) => a + 1, (a) => a * 2 ];
console.log("ops:", ops[0](10), ops[1](10));

// lexical this: arrows run with the this they captured at creation
let box = { v: 100, adjust(k) { const f = () => { this.v += k; }; f(); return this.v; } };
console.log("lexthis:", box.adjust(5));
console.log("lexthis2:", box.adjust(-7));

let obj = {
  base: 10,
  mats: {
    scale: 3,
    run(n) { const g = () => this.scale * n + this.scale; return g(); }
  }
};
console.log("deepthis:", obj.mats.run(4));

// curried arrows: upvalue chains that survive the outer frame's return
const mkAdder = (base) => (n) => base + n;
const add10 = mkAdder(10);
const add20 = mkAdder(20);
console.log("curry:", add10(5), add20(5));

// arrow with statement body + closures over loop-local let
const counters = [];
let k2 = 0;
while (k2 < 3) {
  const cap = k2;
  counters.push(() => cap);
  k2 += 1;
}
console.log("caps:", counters[0](), counters[1](), counters[2]());

// break / continue
let acc = 0;
let i = 0;
while (i < 10) { i += 1; if (i % 2 === 0) continue; if (i > 7) break; acc += i; }
console.log("ctl:", acc);

let out = "";
let a2 = 0;
while (a2 < 3) {
  let b2 = 0;
  while (b2 < 3) {
    b2 += 1;
    if (b2 === 2) break;
    out += "x";
  }
  a2 += 1;
}
console.log("brk:", out);

// hoisting still intact alongside all the new expression forms
console.log("hoist:", later());
function later() { return 99; }

// defaults are re-evaluated per call, and may capture outer scope
let evals = 0;
function bump() { evals += 1; return evals; }
function withDef(n = bump()) { return n; }
withDef();
withDef();
console.log("side:", withDef(5), evals);

// ++ and --: prefix (new value) and postfix (old value), locals + upvalues + members
let n1 = 5;
console.log("post:", n1++);
console.log("post2:", n1);
console.log("pre:", ++n1);
let n2 = 10;
n2--; --n2;
console.log("dec:", n2);
const mk = () => { let c = 0; return { inc: () => ++c, get: () => c }; };
const ctr = mk();
ctr.inc(); ctr.inc(); ctr.inc();
const other = mk();
other.inc();
console.log("counters:", ctr.get(), other.get());
let m = { count: 0, tags: [ { uses: 0 } ] };
m.count++;
m.tags[0].uses++;
console.log("memb:", m.count, m.tags[0].uses);
