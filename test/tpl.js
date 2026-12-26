// Template literals, ternary, typeof. Output must match test/tpl.expected.

const name = "mikro";
console.log(`hello ${name}`);
console.log(`a${1 + 2}b`);
console.log(`empty next`);
console.log(`count: ${1}, ${true}, ${null}, ${undefined}`);
console.log(`nest ${`inner ${name}`} done`);
console.log(`${"s"}` + "x");

const esc = `line1
line2`;
console.log(esc);
console.log(`escaped: \` and \${not-an-expr} end`);

let count = 0;
function tick2() { count += 1; return count; }
console.log(`side: ${tick2()} and ${tick2()}`);

const items = ["a", "b", "c"];
console.log(`list: ${items.join(",")} (${items.length})`);

const cond = true;
console.log(cond ? "yes" : "no");
console.log(0 ? "a" : "b");
console.log(1 ? 2 ? "deep-a" : "deep-b" : "deep-c");
console.log(`tern: ${cond ? `t${1}` : "n"}`);

let x = 10;
x = x > 5 ? x * 2 : x / 2;
console.log("picked:", x);
const maxOf = (a, b) => (a > b ? a : b);
console.log("max:", maxOf(3, 9), maxOf(11, 2));

console.log(typeof 1, typeof "x", typeof true, typeof undefined, typeof null);
console.log(typeof {}, typeof [1], typeof (() => 1), typeof console);
console.log(typeof neverDeclaredEver);
const fnv = function() {};
console.log(typeof fnv, typeof [1].push);
