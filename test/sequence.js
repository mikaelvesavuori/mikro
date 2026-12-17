console.log((1, 2, 3));
let a = 0;
const r = (a = 1, a = 2, a * 3);
console.log(a, r);
for (let i = 0, j = 10; i < 3; i++, j--) console.log(i, j);
let arr = [1, 2, 3];
let out = [];
for (let v of arr) (out.push(v * 2), out);
console.log(out.length, out[0], out[2]);
