// localeCompare — the code-unit comparator (no ICU, no collation):
// the engine's canonical string order, exactly the order sort's
// default comparator uses. The locales/options arguments are accepted
// and ignored. Output must match test/locale-compare.expected
// byte-for-byte; `make test` enforces it. Kept to inputs where the
// code-unit order and the node's ICU default agree (lowercase ASCII,
// digits, prefix pairs).
console.log("x".localeCompare("y"));     // -1
console.log("y".localeCompare("x"));     // 1
console.log("x".localeCompare("x"));     // 0
console.log("ab".localeCompare("abc"));  // -1
console.log("abc".localeCompare("ab"));  // 1
console.log("".localeCompare(""));       // 0
console.log("0".localeCompare("9"));     // -1
console.log("apple".localeCompare("banana")); // -1
console.log("pear".localeCompare("banana"));  // 1
console.log(["c", "a", "b"].sort((p, q) => p.localeCompare(q)).join(",")); // a,b,c
console.log(["pear", "apple", "banana"].sort((p, q) => p.localeCompare(q)).join(",")); // apple,banana,pear
console.log("é".length, "e".localeCompare("f")); // 1 -1 (U+00E9 is one code unit)
console.log(typeof "a".localeCompare);
