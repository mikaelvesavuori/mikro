// The wtf-8 wire : lone unpaired surrogate units ride the
// regex wire un-mangled — non-u atoms match units byte-for-byte, u-mode
// atoms decode a well-formed lead/trail pair as one code point. Byte-
// compared against Node.

const pair = "\uD834\uDF06";
const lone = "\uD834";
const trail = "\uDF06";

// non-u: unit-level matching — atoms match the units anywhere
console.log("plain joined:", /\uD834\uDF06/.test(pair));
console.log("plain lead on pair:", /\uD834/.test(pair));
console.log("plain lead on lone:", /\uD834/.test(lone));
console.log("plain lead on trail:", /\uD834/.test(trail));
console.log("plain trail on pair:", /\uDF06/.test(pair));
console.log("plain trail on trail:", /\uDF06/.test(trail));

// u: code-point atoms — a lone atom matches only a lone unit, never
// half of a valid pair; a joined atom matches the pair
console.log("u joined on pair:", /\uD834\uDF06/u.test(pair));
console.log("u joined on lone:", /\uD834\uDF06/u.test(lone));
console.log("u astral escape on pair:", /\u{1D306}/u.test(pair));
console.log("u astral literal on pair:", /𝌆/u.test(pair));
console.log("u lead on pair:", /\uD834/u.test(pair));
console.log("u lead on lone:", /\uD834/u.test(lone));
console.log("u trail on pair:", /\uDF06/u.test(pair));
console.log("u trail on trail:", /\uDF06/u.test(trail));

// exec: capture atoms over a pair subject keep unit semantics
console.log("exec lead:", JSON.stringify(/\uD834/.exec(pair)));
console.log("exec u joined:", JSON.stringify(/\u{1D306}/u.exec(pair)));

// replace: captures and $& over pairs
console.log("replace:", JSON.stringify(pair.replace(/\uD834/, "X")));
console.log("replace u lead kept out:", JSON.stringify(pair.replace(/\uD834/u, "X")));
console.log("replace astral u:", JSON.stringify(pair.replace(/\u{1D306}/u, "X")));
console.log("replace cap swap:", JSON.stringify("a𝌆b".replace(/(.)(.)/u, "$2$1")));
console.log("replace pair group:", JSON.stringify("x𝌆y".replace(/(\uD834\uDF06)/, "[$1]")));

// split: pairs and lones as separators
console.log("split pair:", JSON.stringify("a𝌆b".split(/𝌆/u)));
console.log("split pair non-u:", JSON.stringify("a𝌆b".split(/𝌆/)));
console.log("split lone:", JSON.stringify("xd\uD834y".split(/\uD834/)));
console.log("split lone u:", JSON.stringify("xd\uD834y".split(/\uD834/u)));
console.log("split all lone:", JSON.stringify("d\uD834d\uD834".split(/\uD834/g)));

// u-mode lastIndex: mid-pair assignments are treated as the pair start
// (both halves) — exec then reports the pair end
function probe(li) {
  const r = /\u{1D306}/gu; r.lastIndex = li; const m = r.exec("a𝌆b");
  return JSON.stringify(m && m[0]) + "|" + r.lastIndex;
}
console.log("li 0:", probe(0), "li 1:", probe(1), "li 2:", probe(2), "li 3:", probe(3));

// class members over astral literals
console.log("class astral:", /[𝌆]/u.test(pair), /[𝌆]/u.test("a"));
console.log("class astral range:", /[\uD800-\uDFFF]/u.test(lone));

// u-mode scanner advances a whole pair, never mid-pair
console.log("dot u on pair:", JSON.stringify(/./u.exec(pair)[0]));
console.log("dot all u:", JSON.stringify(/./u.exec("\uD834")[0]));

// a global walk over two pairs finds both
console.log("global match:", JSON.stringify("𝌆x𝌆".match(/\u{1D306}/gu)));
