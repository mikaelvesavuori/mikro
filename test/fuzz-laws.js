/* — the fuzz-found laws, one pin per divergence class the
 * differential fuzzer shook out of the engine. Every row is node-true
 * (expected generated from the Node 26 oracle); the out-of-profile cuts live
 * in docs/deviations.md, not here.
 * Classes pinned: the NaN tag gate (unary minus over NaN must not
 * forge a value bitwise-equal to the object tag — a memory-safety class), unary
 * plus as a real ToNumber, ToPrimitive for arrays/regex in arithmetic and
 * the relational family with the NaN-not-complement law, the classic-for
 * var hoist (the header's var is function-scoped; let keeps the
 * per-iteration copy law), the splice pool-ref whitelist (undeclared
 * assignment inside a switch must not read a number as its name string),
 * console's bare-regex /source/flags render, inspect's
 * control-char escapes and key quoting, empty containers at depth,
 * Object.* ToObject refusals, the Set iterator faces + forEach, JSON
 * parse's ToNumber-coerced argument and keyword shortform errors, replace
 * law over sticky anchors and the $N-literal law, the empty regexp
 * classes [] and [^], and btoa/atob. */

// — the NaN tag gate: unary minus on the canonical NaN must not forge
// the negative-pattern bits (which bitwise equal the M_TAG_OBJ space)
{
  const sink = [];
  for (const v of ["number", "", "abc"]) {
    sink.push(-v);
    sink.push(+(typeof v));
    sink.push(-v === -v);
  }
  console.log("nan-gate:", sink.map((x) => (x !== x ? "NaN" : String(x))).join(","));
}
console.log("neg-nan-typeof:", typeof -(typeof 10), -"x" < 5, -"x" >= 5, ("3.125" <= undefined), ("3.125" < undefined));

// — unary plus is ToNumber; arrays ToPrimitive join
console.log("unary-plus:", +"5", +("a"), +(null), +([]), +([7]), 5 + +("2"), -[7]);
console.log("to-prim-arith:", 5 + [7], [7] + 5, [1, 2] + 1, +({}), -({}));

// — relational family: ToPrimitive then string-or-number; NaN never
// crosses; complements are not the law
console.log("relational:", ([-1, 255, []] < /0{1,3}?/gy), ("b" <= "a"), ("a" <= "a"), (2 <= 2), ("5" <= [6]), ([6] >= 7));

// — the classic-for var hoist: one function-scoped binding, shared by
// closures; the let sibling keeps per-iteration copies
{
  var accHoist = [];
  for (var jv = 0; jv < 2; jv++) accHoist.push(() => jv);
  console.log("var-closures:", accHoist[0](), accHoist[1](), typeof jv, jv);
}
{
  var accLet = [];
  for (let jl = 0; jl < 2; jl++) accLet.push(() => jl);
  console.log("let-closures:", accLet[0](), accLet[1]());
}
for (var kk = 0; kk < 3; kk++) {}
console.log("post-loop-var:", kk);
console.log("inner-block-var:", (() => { { var iv = 5; } return iv; })());

// — the splice whitelist: an undeclared assignment inside a switch must
// refuse loudly (the stale-pool bug read a number as a name and crashed);
// strict on both sides via the directive, the name is the pin
console.log("switch-undeclared:", (() => { "use strict"; try { switch (1) { case 1: nope = 5; } return "no-throw"; } catch (e) { return e.name; } })());

// — console: bare regexes render /source/flags; control chars escape;
// non-identifier keys quote; empty containers survive depth
{
  const re = /a(b+)[ce]?/giy;
  console.log(re, [re, "s"], { r: re });
  console.log(["\x01", "\t", "q't", 'has "dq"'], ["\x7f", "\x00", "\v"]);
  console.log({ 0: 1, n: 2, "k-x": 3, "9b": 4, $ok: 5 });
  console.log({ id: [ { q: 1 }, { x: { s: 4 }, id: [] } ] });
  console.log(String(re), "p" + /q/i, `${/z/g}`);
}

// — Object statics refuse null/undefined with the conversion text
console.log("object-null:", ["keys", "values", "entries"].map((k) => { try { Object[k](null); return "no-throw"; } catch (e) { return e.message; } }).join("|"));
console.log("object-num:", Object.keys(5).length, Object.values(true).length, Object.keys([1, 2]).join(","));

// — the Set iterator faces + forEach; Map's named iterators + forEach
{
  const st = new Set([1, "1", 1, 2]);
  const mp = new Map([[1, "one"], ["k", 2]]);
  console.log("set-identity:", Set.prototype.keys === Set.prototype.values, Set.prototype[Symbol.iterator] === Set.prototype.values);
  console.log("map-identity:", Map.prototype[Symbol.iterator] === Map.prototype.entries);
  console.log("set-faces:", JSON.stringify([...st.keys()]), JSON.stringify([...st.entries()]), st.size, st.has("1"));
  console.log("map-faces:", JSON.stringify([...mp.keys()]), JSON.stringify([...mp.values()]), JSON.stringify([...mp.entries()]));
  const sacc = []; st.forEach((v, k, s) => sacc.push(v + ":" + k + (s === st ? "=self" : "")));
  console.log("set-forEach:", sacc.join("|"));
  const macc = []; mp.forEach((v, k, m) => macc.push(v + "/" + k + (m === mp ? "=self" : "")));
  console.log("map-forEach:", macc.join("|"));
  console.log("map-null-ctor:", new Map(null).size, new Set(null).size);
  console.log("iter-self:", JSON.stringify(st.keys().next()), [...st.keys()][0]);
}

// — JSON.parse: ToString-coerced argument; the keyword shortform errors;
// empty input's literal text; valid payloads unaffected
console.log("json-parse:", JSON.parse(5), JSON.parse(true), JSON.parse(null), JSON.parse([1]));
console.log("json-parse-err:", [undefined, "NaN", "Infinity", ""].map((v) => { try { JSON.parse(v); return "no-throw"; } catch (e) { return e.name + "|" + e.message; } }).join(" / "));
console.log("json-roundtrip:", JSON.stringify(JSON.parse('{"a":[1,2,{"b":null}]}')));

// — replace: sticky anchors hold through @@replace; $N over missing
// groups stays literal; two-digit prefers the wide group; unset groups
// substitute empty; the driving flags' write-back law ends at 0
{
  const rl1 = /x/g; rl1.lastIndex = 5;
  console.log("replace-li:", "xaxa".replace(rl1, "y"), rl1.lastIndex);
  const rl2 = /x/y;
  console.log("replace-sticky:", "abab".replace(/(\S{1,3}|1*)$/y, "<$&$1x>"), "xaxa".replace(rl2, "y"), rl2.lastIndex);
  console.log("replace-dollar:", "ab".replace(/b/, "<$1x>"), "ab".replace(/(a)b/, "<$12>"), "ab".replace(/(a)b/, "<$1$2x>"), "ab".replace(/(x)?b/, "[$1]"), "abc".replace(/(?=(b))b/, "[$1]"));
  // — the gy empty-match loop (the fuzz hang class): 12 empty
  // replacements over an 11-char subject, g resets a preset
  // lastIndex, the trailing over-run miss zeroes it; y-only keeps
  // the preset, over-runs miss (never a clamp), and an empty hit at
  // EOF replaces with the prefix intact
  const gy1 = /\s??/gy;
  console.log("replace-gy-empty:", JSON.stringify("AAA bbb AAA".replace(gy1, "<>")), gy1.lastIndex);
  const gy2 = /a[bc]/gy; gy2.lastIndex = 2;
  console.log("replace-gy-preset:", "xxabcab".replace(gy2, "-"), gy2.lastIndex);
  const yo1 = /a/y; yo1.lastIndex = 9;
  console.log("replace-y-overrun:", "xxabcab".replace(yo1, "-"), yo1.lastIndex);
  const yo2 = /x?/y; yo2.lastIndex = 2;
  console.log("replace-y-eof:", "ab".replace(yo2, "-"), yo2.lastIndex);
  const yo3 = /z/y; yo3.lastIndex = 4;
  console.log("replace-y-miss-prefix:", "xxabcab".replace(yo3, "-"), yo3.lastIndex);
  const gtail = /b*/g;
  console.log("replace-g-tail:", "abcb".replace(gtail, "-"), gtail.lastIndex);
  // — the ToInt32 law: bitwise coercions truncate toward zero before the
// mod-2^32 wrap (node: (-1.25)|0 is -1, never floor)
console.log("i32:", (-1.25) | 0, (-1.25) & 255, (-1.25) >> 0, (-1.25) >>> 0, (-255.9) | 0, ({} >> undefined), (-1.25) | (-0.9), 2147483649.99 | 0, 4294967297.5 | 0);

// — the g-match classes: an end-anchored pattern matches once (the
  // empty-match advance keys off the match position, never the search
  // origin — /1*?$/g over "999" is [""] both engines); a gy face
  // stops at its first sticky miss; the driving write-backs run
  // through @@match (global resets first; the exit zero always lands)
  console.log("match-empty-anchor:", JSON.stringify("999".match(/1*?$/g)), JSON.stringify("9 99 999".match(/1*?$/g)), JSON.stringify("ab".match(/b*$/g)), JSON.stringify("ab".match(/b*g/)));
  console.log("match-gy:", JSON.stringify("ab".match(/[b]/gy)), JSON.stringify("xxabcab".match(/a[bc]/gy)));
  var gme = /a[bc]/gy; gme.lastIndex = 2;
  console.log("match-gy-preset:", JSON.stringify("xxabcab".match(gme)), gme.lastIndex);
  console.log("match-y-anchored:", JSON.stringify("alpha beta 1_two  a".match(/[_]{1,3}/isy)));
  {
    const yf = /a/y; yf.lastIndex = 2;
    console.log("match-y-preset:", JSON.stringify("xxabcab".match(yf)), yf.lastIndex);
  }
  // — the coercion family : match/search build a regex from
  // undefined (empty pattern) or any ToString face; replace/split
  // search a literal substring ("undefined" itself for undefined)
  console.log("match-coerce:", JSON.stringify("55x".match(55)), JSON.stringify("ab".match(true)), JSON.stringify("abc".match(undefined)), JSON.stringify("abc".match(null)), JSON.stringify("ab".match({})), JSON.stringify("aba".match("a")), JSON.stringify("ab".match([])));
  console.log("replace-needle-coerce:", JSON.stringify("a5b".replace(5, "x")), JSON.stringify("abc".replace(undefined, "x")), JSON.stringify("abcd".replace({}, "X")), JSON.stringify("abc".replace("b", "$1$&")));
  // — GetSubstitution over literal needles (string-search replace
  // substitutes the $$/$&/`$` `/`$'` family verbatim; $N has no
  // captures so it stays literal) — the fn replacer's result stays
  // verbatim
  console.log("replace-needle-dollar:", "abc".replace("b", "[$$][$&][$`][$']][$1][$0]"), "prefixMATCHsuffix".replace("MATCH", "[$`|$'|$&]"), "abc".replace("b", function (m, o, s) { return m + o + "|" + "$&"; }));
  var srx = /b/g; srx.lastIndex = 1;
  var syx = /b/y; syx.lastIndex = 1;
  console.log("search:", "ab".search(/b/), "a b".search(/b/g), "ab".search(srx), srx.lastIndex, "ab".search(syx), syx.lastIndex, "ab".search(), "ab".search(undefined), "ab".search(5), "ab".search({}), "ab".search([]), "ab".search(/z/), "ab".search("b"));
}

// — the empty regexp classes: [] matches nothing, [^] matches any char
console.log("empty-classes:", /[]/.test("x"), /[^]/.test("x"), "a".match(/[^]/)[0], JSON.stringify("abab".match(/[^]b/g)));

// — btoa/atob: Latin1 encode, forgiving decode, node's error texts
console.log("b64:", btoa("mikro AB+"), atob("bWlrcm8gQUIr"), btoa("\xe9"), [atob("YQ"), atob("YQ==")].length);
console.log("b64-err:", ["\u0100"].map((v) => { try { btoa(v); return "no-throw"; } catch (e) { return e.name + "|" + e.message; } })[0], ["A", "bw=", "==", "b*=="].map((v) => { try { atob(v); return "no-throw"; } catch (e) { return e.message; } }).join("/"));
console.log("b64-ws:", atob(" b w = = "));
