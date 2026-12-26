// The Math.cbrt twin — census measured cbrt.c at 54.55%
// covered. Edge matrix pinned vs node 26: exact cubes (signs, zero
// sign via the 1/cbrt(-0) probe), perfect powers, negative cubes,
// fractional/odd values, huge and subnormal magnitudes, MAX_VALUE,
// infinities and NaN.
const vals = [0, -0, 1, -1, 8, -8, 27, -27, 125, -125, 343, -343, 1000, -1000,
              1728, -1728, 2, 3, 10, 100, -100, 1000000, -1000000,
              0.001, 0.125, -0.125, 1e300, -1e300, 1e-300, 5e-324,
              Number.MAX_VALUE, Number.MIN_VALUE, Infinity, -Infinity, NaN];
for (const v of vals) console.log(String(v), "=>", String(Math.cbrt(v)));
console.log("sign-of-negative-zero:", 1 / Math.cbrt(-0));
console.log("two's-cube:", Math.cbrt(2) * Math.cbrt(2) * Math.cbrt(2));
console.log("cbrt-of-cube:", Math.cbrt(Math.cbrt(Math.cbrt(512))));
