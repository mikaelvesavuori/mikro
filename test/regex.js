// The RegExp engine (deviation #14). Output must match test/regex.expected
// byte-for-byte.

const re = /^[a-z]+\d{1,3}T[a-z]\d{6,9}[a-z]{0,2}/i;
function classify(s) {
  const m = s.match(re);
  return m === null ? "no" : m[0];
}
console.log("ttl 1:", classify("hot5Ta1234567a"));
console.log("ttl 2:", classify("abc12Ta123456789bc"));
console.log("ttl 3:", classify("x"));

// anchors
console.log("anchors:", "match".match(/^match$/) !== null, "a match b".match(/^match$/) === null);

// alternation
const alt = /cat|dog|bird/;
console.log("alt:", "i have a dog".match(alt)[0], "i have a cat".match(alt)[0]);

// character classes and ranges and negation
const cls = /[a-f]+/;
const neg = /[^a-f]+/;
const inWord = /[0-9a-f]+/;
console.log("cls:", "abcdef123".match(cls)[0], "xyz".match(neg)[0], "deadBEEF".match(inWord)[0]);

// groups and backrefs are out — but capturing groups work
const cap = /(ab)(cd)/;
const m = "xxabcdzz".match(cap);
console.log("cap:", m[0], m[1], m[2]);

// non-capturing groups
const nc = /(?:ab|cd)+/;
console.log("nc:", "xcdabq".match(nc)[0]);

// dot and identity escapes
console.log("dot:", "a.b.c".match(/a\.b/)[0], "literal:", "x+y".match(/x\+y/)[0]);

// digit/word/space classes
console.log("classes:", "a1 b2".match(/\d{1,2} \w+/)[0], "ws:", "a  b".match(/a\s+b/)[0]);

// braces quantifiers, bounded
console.log("braces:", "aaaa".match(/a{2}/)[0], "exact:", "aaa".match(/a{3}/)[0], "open:", "aaaaa".match(/a{2,}/)[0]);

// case-insensitive flag
console.log("iflag:", "HeLLo World".match(/hello/i)[0], "iflag2:", "ABC".match(/abc/i)[0]);

// greedy backtracking
console.log("greedy:", "<b>bold</b>".match(/<b>.*<\/b>/)[0]);

// multiple matches via .match (returns plain Array or null)
console.log("nomatch:", "zzz".match(/a+/) === null);

// (pattern compile errors are SyntaxError at the literal position,
// at compile time — they cannot be detected by the running program,
// which is the correct semantics for a bad literal in source)

// word boundaries
const hb = /\bhandler\b/;
console.log("boundary:", hb.test("handler"), hb.test("myhandler"), hb.test("handler!"), hb.test("x handler y"), hb.test("handlers"), hb.test("_handler"), hb.test("handler_"));
console.log("not boundary:", /\Bhandler\B/.test("myhandlerx"), /\Bhandler\B/.test("handler"));
console.log("class bs:", /[\b]/.test("a\bc"), /[\b]/.test("abc"));
console.log("class capB:", /[\B]/.test("B"), /[\B]/.test("A"));
console.log("repl boundary:", "foo handler bar".replace(hb, "HANDLER"));

// lazy quantifiers, hex escapes, Annex-B literal braces/brackets
console.log("lazy:", "aaab".match(/a+?b/)[0], "x /* ab */ y /* cd */ z".replace(/\/\*[\s\S]*?\*\//g, ""));
console.log("lazy min0:", "b".match(/a*?b/)[0], "tags:", "<a><b>".match(/<.*?>/)[0]);
console.log("hex:", /^[\x00-\x7F]*$/.test("abc"), "A".match(/[\x41-\x5A]/)[0], /[\x61]/.test("a"));
console.log("lit braces:", "{".match(/{/)[0], "}".match(/}/)[0], "aab".match(/^a{2}b$/)[0], "a{2}b".match(/a\{2\}b/)[0]);
console.log("lit bracket:", "a]b".match(/]/)[0]);
// — the loudness-audit pins: unit-truth atoms, terminology, new surfaces —
// dot semantics: per code unit, terminators reject (V8 non-unicode truth)
console.log("dot-CR:", /a.c/.test("a\rc"), /.b/.test("\rb"));
console.log("dot-LS-PS:", /./.test("h\u2028ush".slice(1,2)), /./.test("x\u2029".slice(1,2)));
console.log("dot-unit:", "é".replace(/./g, "x"), "£".replace(/./, "x"));
console.log("dot-astral:", "😀".replace(/./g, "x"));
console.log("dot-astral-abc:", "a😀b".replace(/./g, "x"));
console.log("cls-unit:", "é".replace(/[^\n]/g, "y"), "é".replace(/[é]/g, "z"));
console.log("cls-member-fold:", /[ä]/i.test("Ä"), /ä/i.test("Ä"), /Ä/i.test("ä"));
console.log("fold-greek-cyr:", /Ω/i.test("ω"), /ж/i.test("Ж"));
console.log("scan-units:", "a\u2028b".replace(/./g, "x"), "a\rb".replace(/./g, "x"));
// exec/match spans across the unit map (the astral halves are real units)
console.log("execspan:", /./.exec("😀")[0].length, /./.exec("😀")[0] === "😀".slice(0,1));
console.log("match-global:", JSON.stringify("ab".match(/b*/)), JSON.stringify("aXbXc".match(/X/g)), "nope".match(/z/g) === null);
console.log("match-global-empty:", JSON.stringify("ab".match(/b*/g)), JSON.stringify("axb".split(/x*/)));
// split(regexp): the real RegExp separator tier
console.log("split-re:", JSON.stringify("abc".split(/b/)), JSON.stringify("aScXb".split(/[bX]/)));
console.log("split-re-cap:", JSON.stringify("aXbXc".split(/(X)/)));
console.log("split-re-lim:", JSON.stringify("abc".split(/b/, 1)));
console.log("split-re-nonascii:", JSON.stringify("é".split(/./)), JSON.stringify("😀a".split(/./)));
// identity escapes (Annex B): the corrected storage
console.log("id-esc:", new RegExp("\\/:").test("x/:y"), new RegExp("a\\/b").test("a/b"), new RegExp("\\.:").test("x.:y"));
// loud-only pin (node accepts [^non-ASCII]; micro's byte-set complementation
// is unsound for cross-character subjects, so the profile rejects loudly —
// boundary-classified in the t262 runner, never silently wrong):
// new RegExp("[^ä]") throws SyntaxError:
// "negated classes with non-ASCII members are not in the Mikro..."

// — the flags m/s/y, the lastIndex law, lookahead,
// backreferences — every row node-probed. The out-of-profile cuts stay
// loud outside the corpus: u/v/d flags, lookbehind, named groups, \k,
// multi-digit backrefs, the Annex-B octal fallback — the boundary
// phrases carry them.
console.log("f-m:", "a\nb".match(/^b/m) ? "hit" : "miss",
            "a\nb".match(/^b/) ? "hit" : "miss",
            "ab\n".match(/b$/m) ? "hit" : "miss",
            "ab\n".match(/b$/) ? "hit" : "miss");
console.log("f-s:", /a.b/s.test("a\nb"), /a.b/.test("a\nb"));
const fy = /b/y;
console.log("f-y:", fy.exec("ab"), fy.lastIndex);
fy.lastIndex = 1;
console.log("f-y-hit:", JSON.stringify(fy.exec("ab")), fy.lastIndex);
fy.lastIndex = 2;
console.log("f-y-off:", fy.exec("ab"), fy.lastIndex);
const fg = /\d+/g;
console.log("f-g:", JSON.stringify(fg.exec("a12b34")), fg.lastIndex,
            JSON.stringify(fg.exec("a12b34")), fg.lastIndex,
            fg.exec("a12b34"), fg.lastIndex,
            JSON.stringify(fg.exec("a12b34")), fg.lastIndex);
const ft = /x/g;
console.log("f-t:", ft.test("x"), ft.lastIndex, ft.test("x"), ft.lastIndex);
const fn = /a/;
fn.lastIndex = 9;
console.log("f-plain:", JSON.stringify(fn.exec("bab")), fn.lastIndex);
const fflags = new RegExp("a", "ysimg");
console.log("f-flags:", fflags.flags, fflags.global, fflags.ignoreCase,
            fflags.multiline, fflags.dotAll, fflags.sticky,
            fflags.hasIndices);
console.log("f-lit:", /a/msy.flags, /a/msy.dotAll, /a/msy.sticky);
const fwr = /a/g;
fwr.lastIndex = 3;
console.log("f-writable:", fwr.lastIndex === 3);
console.log("f-la:", /a(?=b)/.exec("ab")[0],
            JSON.stringify(/(?=(b))b/.exec("ab")),
            /a(?!b)/.exec("ab"), /a(?!c)/.exec("ab")[0],
            JSON.stringify(/(?!bc)./.exec("bc")));
console.log("f-br:", /(\w)\1/.exec("oo")[0], /(\w)\1/.exec("oa") === null,
            /(ab|cd)\1$/.exec("xabab")[0],
            JSON.stringify(/(?:(a)|\1x)/.exec("x")),
            JSON.stringify(/(a)?\1a/.exec("a")),
            JSON.stringify(/(a*)\1b/.exec("b")));
console.log("f-br-i:", /(a)\1/i.test("Aa"),
            "Ab".replace(/(a)b/i, "[$1$1]"));
