'use strict';
// (Unicode White_Space slice): String.prototype.trim and the
// regex \s class strip the full WhiteSpace ∪ LineTerminator set.
// Node 26.15.0 oracle.
const all = [0x0009,0x000A,0x000B,0x000C,0x000D,0x0020,0x00A0,0x1680,0x2000,0x2001,0x2002,0x2003,0x2004,0x2005,0x2006,0x2007,0x2008,0x2009,0x200A,0x2028,0x2029,0x202F,0x205F,0x3000,0xFEFF];
let bad = 0;
for (const u of all) {
  const s = String.fromCodePoint(u) + "x" + String.fromCodePoint(u);
  if (s.trim() !== "x") { console.log("trim FAIL", u.toString(16)); bad++; }
  if (s.trimStart() !== "x" + String.fromCodePoint(u)) { console.log("trimStart FAIL", u.toString(16)); bad++; }
  if (s.trimEnd() !== String.fromCodePoint(u) + "x") { console.log("trimEnd FAIL", u.toString(16)); bad++; }
  if (!new RegExp("\\s").test(String.fromCodePoint(u))) { console.log("\\s FAIL", u.toString(16)); bad++; }
}
console.log("unicode-ws:", bad === 0 ? "all 25 code points strip and match \\s" : bad + " FAILED");
// U+0085 nel is not WhiteSpace in es (category Cc) — node agrees it stays
console.log("NEL stays:", "\u0085x\u0085".trim() === "\u0085x\u0085");
