// for / for-of / break / continue with unwinding. Output must match
// test/forloop.expected byte-for-byte.

let sum = 0;
for (let i = 0; i < 5; i++) { sum += i; }
console.log("sum:", sum);

for (let i = 9; i >= 0; i -= 3) { console.log("down:", i); }

for (;;) { console.log("once"); break; }

let letters = "";
for (const ch of "abc") { letters += ch; }
console.log("of-string:", letters);

let joined = "";
for (const item of [10, 20, 30]) { joined += item; }
console.log("of-arr:", joined);

const keepers = [];
for (const n of [1, 2, 3, 4, 5]) {
  if (n % 2 === 0) continue;
  keepers.push(n);
}
console.log("odds:", keepers);

let pairs = "";
for (let i = 0; i < 3; i++) for (let j = 0; j < 3; j++) {
  if (j === 1) break;
  pairs += `${i}${j} `;
}
console.log("pairs:", pairs);

// per-iteration binding: closures keep their own element/value
const caps = [];
for (const x of [1, 2, 3]) { caps.push(() => x); }
console.log("caps:", caps[0](), caps[1](), caps[2]());

const fcaps = [];
for (let k = 0; k < 3; k++) { fcaps.push(() => k); }
console.log("fcaps:", fcaps[0](), fcaps[1](), fcaps[2]());

// loop-header scope ends with the statement
let total = 10;
const grid = [ [1, 2], [3, 4] ];
for (const row of grid) { for (const cell of row) total += cell; }
console.log("grid:", total);

// continue/break out of blocks with locals: stack unwinds cleanly
let acc = 0;
for (let i = 0; i < 4; i++) {
  const t = i * 10;
  if (t === 10) continue;
  if (t === 30) break;
  acc += t;
}
console.log("unwind:", acc);

let tags = "";
for (const w of ["a", "b", "c"]) {
  const tag = w + "!";
  if (w === "b") continue;
  tags += tag;
}
console.log("tags:", tags);

// closures per iteration combined with mutations through them
const counters = [];
for (let i = 0; i < 3; i++) { let local = i * 100; counters.push(() => { local += 1; return local; }); }
counters[0]();
counters[0]();
console.log("closure-locals:", counters[0](), counters[1](), counters[2]());

// array-literal elisions: every comma adds a slot (holes read as
// undefined in the flat model)
console.log("elisions:", [1,,].length, [,,,].length, [,].length, [,,,,,].length, [1, , 2, ,].length);
