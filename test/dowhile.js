// do-while: body-first loops. Output must match test/dowhile.expected
// byte-for-byte.

// the body runs at least once
let n = 0;
do { n += 1; } while (n < 0);
console.log("at-least-once:", n);

let i = 0;
do { i++; } while (i < 3);
console.log("i:", i);

// continue re-evaluates the condition, not the body
let c = 0, it = 0;
do { c++; if (c === 2) continue; it += c; } while (c < 4);
console.log("cont:", c, it);

// break terminates without probing the condition
let b = 0;
do { b++; if (b === 5) break; } while (true);
console.log("b:", b);

// nesting with fresh per-iteration bindings
let grid = "";
let x = 0;
do {
  let y = 0;
  do { grid += `${x}${y} `; y++; } while (y < 2);
  x++;
} while (x < 2);
console.log("grid:", grid);

// per-iteration captures keep their own values
const fs = [];
let k = 0;
do { let local = k; fs.push(() => local); k++; } while (k < 3);
console.log("caps:", fs[0](), fs[1](), fs[2]());

// single-statement bodies (no braces)
let s = 0;
do s += 4; while (s < 12);
console.log("s:", s);

// a do-while inside a switch, with a break in each
let tries = 0;
switch (1) {
  case 1:
    do { tries++; if (tries === 3) break; } while (tries < 99);
    console.log("tries:", tries);
    break;
}
console.log("done");
