// Variables, scoping, comparisons, control flow. Output must match
// test/control.expected byte-for-byte; `make test` enforces it.
let x = 10;
const y = 3;
let z = x + y * 2;                 // 16
console.log("z:", z);
x = x + 1;
console.log("x:", x);              // 11
x += 5; x -= 1; x *= 2;
console.log("final x:", x);        // 30
let m = 2, n = 3;
console.log("mn:", m * n);        // 6

let a = 1; let b = 2;
if (a < b) console.log("lt");
if (a > b) console.log("bad");
if (a < 2) { console.log("scoped"); } else { console.log("else"); }
if (a >= 2) console.log("ge"); else console.log("no-ge");

console.log("eq:", a == 1, a === 1, a == "1", a === "1");
console.log("neq:", a != 2, a !== 1);
console.log("mixed:", "5" == 5, null == undefined, null === undefined);
console.log("cmp:", "apple" < "banana", 3 <= 3, 4 > 5);
console.log("logic:", 1 && 2, 0 || "d", !0, !1, !"", !"x");

let i = 0;
while (i < 3) { console.log("iter", i); i += 1; }

let total = 0;
let k = 1;
while (k <= 10) { total += k; k += 1; }
console.log("sum:", total);       // 55

let shadow = 1;
{ let shadow = 2; console.log("inner:", shadow); }
console.log("outer:", shadow);

console.log("undefined:", undefined, 1 < undefined);

if (a == 1) if (b == 2) console.log("nested if");

let count = 0;
let w = 10;
while (w > 0) { w -= 3; count += 1; }
console.log("w:", w, "count:", count);

// labels (spec): loops, labelled blocks, stacked labels — break/continue
// bind to the named context, unlabeled break may not bind to a block
let log = [];
outer: for (let i = 0; i < 4; i++) {
  inner: for (let j = 0; j < 4; j++) {
    if (i === 0) continue outer;
    if (i === 1) continue inner;
    if (i === 2 && j === 2) break outer;
    if (i === 3 && j === 1) break inner;
    log.push(i + "-" + j);
  }
  log.push("after-inner-" + i);
}
console.log("label matrix:", log.join(","));
function blocky() {
  blk: {
    if (true) break blk;
    console.log("never");
  }
  return "block done";
}
console.log("labelled block:", blocky());
let scanSum = 0;
scan: for (const n of [1, 2, 3, 4, 5]) {
  if (n === 2) continue scan;
  if (n === 4) break scan;
  scanSum += n;
}
console.log("labelled for-of:", scanSum);
nested: deep: while (true) { break nested; console.log("never"); }
console.log("stacked labels:", "survived");
console.log("label iife:", (() => { let count = 0; L: for (const a of [1, 2]) { for (const b of [1, 2]) { count++; continue L; } } return count; })());
outer: { inner: for (const x of [7]) { break outer; } }
console.log("loop inside labelled block:", "bound");
seq1: { break seq1; }
seq1: { break seq1; }
console.log("sequential same-name labels ok");

// — real ASI: a missing ';' is legal only across a line terminator —
// (restricted productions: return's operand must start on its line)
function asiReturn() {
    return
        99
}
console.log("ASI return:", asiReturn())
do {
    let once = 1
    console.log("do-while bodies:", once)
} while (false) console.log("after do-while:", "same line is legal (rule 3)")
let pre = 1 // line comment counts
/* a multi
   line comment counts too */ let post = 2
console.log("nlb decls:", pre + post)
let counter = 0
counter++
++counter
console.log("own-line incs:", counter)
outer: for (let i = 0; i < 2; i++) {
    for (let j = 0; j < 2; j++) {
        if (j) {
            break
            outer
        }
        counter++
    }
}
console.log("break-nlb label untouched:", counter)
console.log("throw same-line:", (() => { try { throw new Error("t") } catch (e) { return e.message } })())

// — spec var-hoisting: var in a block binds at function scope —
function hoistBasic() { { var x = 1; var y; } return x + ":" + y; }
console.log("hoist basic:", hoistBasic());
function hoistChain() { { var a = 1, b = 2; } return [a, b].join(","); }
console.log("hoist chain:", hoistChain());
function hoistLoop() { for (let i = 0; i < 2; i++) { var v = i + 1; } return v; }
console.log("hoist loop:", hoistLoop());
function hoistSwitch() { switch (1) { case 1: var sv = 42; } return sv; }
console.log("hoist switch:", hoistSwitch());
function hoistShadow(p) { var x = p; { var x = 7; } return x; }
console.log("hoist redeclare:", hoistShadow(3));
function lexicalStays() { { let lv = 9; } return typeof lv === "number" ? "LEAK" : "gone"; }
console.log("let stays scoped:", lexicalStays());
function sameBlockMix() { { var vv = 1; let ll = 2; } return vv + ":" + (typeof ll === "number" ? "LEAK" : "gone"); }
console.log("mixed block:", sameBlockMix());
