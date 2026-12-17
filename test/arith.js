// Expressions — numbers, arithmetic, coercions: precedence-climbed into real bytecode.
// Output must match test/arith.expected byte-for-byte; `make test` enforces it.
console.log(1 + 2 * 3);                     // 7
console.log((1 + 2) * 3);                   // 9
console.log(0.1 + 0.2);                     // 0.30000000000000004
console.log(1 / 3);                         // 0.3333333333333333
console.log(7 % 3);                         // 1
console.log(-(3 + 4) * 2);                  // -14
console.log(1e3);                           // 1000
console.log(0xff);                          // 255
console.log("count: " + 42);                // count: 42
console.log("x" + 1 + 2);                   // x12
console.log(true, false, null, undefined);  // true false null undefined
console.log("5" - 2);                       // 3
console.log(-0.5 + 1);                      // 0.5
console.log(1 + true);                      // 2

// ToPrimitive in `+`: reference operands fold to their string forms
// (arrays join, objects "[object Object]"); no valueOf protocol —
// functions stringify as the inspect form (fn source strings out of slice)
console.log("arr + num:", [1, 2] + 1);
console.log("obj + num:", {} + 5);
console.log("str + arr:", "x" + [1, 2]);
console.log("nested:", [[1, 2], [3]] + "");
console.log("set/map:", new Set([1]) + "s", new Map() + "s");
let acc = "";
acc += [9, 8];
console.log("compound arr:", acc);
console.log("template arr:", `${[3, 4]}`);
console.log("booleans numeric:", true + 1, false + 1);
