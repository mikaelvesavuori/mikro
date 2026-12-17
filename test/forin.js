const obj = { b: 1, a: 2, c: 3 };
const seen = [];
for (const k in obj) seen.push(k + "=" + obj[k]);
console.log(seen.join(","));
for (const k in [10, 20, 30]) console.log("arr", k);
let count = 0;
for (const k in obj) { count++; if (k === "a") break; }
console.log("count", count);
for (const k in {}) console.log("unreachable");
console.log("empty ok");
const deep = { x: { y: 1, z: 2 } };
const out = [];
for (const outer in deep) for (const inner in deep[outer]) out.push(outer + "." + inner);
console.log(out.join(","));
for (const k in obj) { if (k === "a") continue; console.log("skip", k); }
