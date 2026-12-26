// Line terminators: U+2028 line separator and U+2029 paragraph separator
// terminate single-line comments (spec §11.4) and regex literals, exactly
// like \n and \r . Hashbang is out of scope here (its own law).
// Pinned byte-true vs the Node 26 oracle.
const before = 'a'; // comment
const after = 'b';  // comment
const block = `x`;
console.log(before, after, block);
const re = /x/;
console.log('regex ok:', re.test('xoxo'));
function classify(s) { //
  return s.length;
}
console.log('classify:', classify('abcd'));
