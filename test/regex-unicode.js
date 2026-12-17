// — the `u` tier: property escapes, code-point atoms, full-fold
// classes, the u-mode grammar laws, the RegExp @@-methods and the
// lastIndex law. Byte-pinned against node 26 (the corpus law); any line
// that diverges means mikro's `u` implementation is wrong, not the pin.

// astral atoms and \u{...} (the \u{...} escape outside u-mode is a loud
// refusal in mikro — documented; non-u joins use the hex-escape form)
console.log("astral:", /\u{10306}/u.test("\u{10306}"), /\u0041/.test("A"));
console.log("join:", /a\u{1044C}/u.test("a\u{1044C}"), /\uD834\uDF06/u.test("\u{10306}"));
console.log("escaped:", /\u{1D306}/u.test("\u{10306}"), /\u0041\u0062/u.test("Ab"));

// property escapes — general category, script, script-extensions, binary
console.log("gc L:", /\p{Letter}/u.test("β"), /\p{L}/u.test("β"), /\P{Letter}/u.test("β"), /\p{Letter}/u.test("1"));
console.log("gc Nl:", /\p{Nl}/u.test("Ⅰ"), /\p{Nl}/u.test("１"));
console.log("sc:", /\p{Script=Greek}/u.test("β"), /\p{sc=Greek}/u.test("β"), /\p{Script_Extensions=Greek}/u.test("β"), /\p{Script=Latin}/u.test("β"));
console.log("scx:", /\p{scx=Greek}/u.test("Ω"));
console.log("bin:", /\p{White_Space}/u.test("\u{FEFF}"), /\p{White_Space}/u.test("\u{0085}"), /\p{Any}/u.test("Ω"), /\p{Assigned}/u.test("\u{0378}"));
console.log("num:", /\p{Nd}/u.test("Ⅷ"), /\p{Nd}/u.test("9"));

// full folds (CaseFolding C+S) and class fold-closure
console.log("fold:", /\p{Letter}/iu.test("Ω"), /\p{Lu}/iu.test("ω"), /Σ/iu.test("ς"), /\p{Cased}/iu.test("K"));
console.log("kfold:", /\p{LC}/iu.test("κ"), /\u212A/iu.test("k"));

// u \s: White_Space − U+0085 + U+FEFF
console.log("u-s:", /\s/u.test("\u{0085}"), /\s/u.test("\u{FEFF}"), /\s/u.test("\u{00A0}"), /\s/u.test(" "));

// negated astral classes
console.log("neg:", /[^α]/u.test("α"), /[^\u{10306}]/u.test("\u{10306}"), /[^\p{Letter}]/u.test("β"), /[^α]/u.test("a"));

// the u-mode grammar laws: quantifiable-assertion quantifier, trailing
// input, identity-escape restriction, empty groups
try { new RegExp("^*", "u"); console.log("q-assert: accepted"); } catch (e) { console.log("q-assert:", e.constructor.name); }
try { new RegExp("("); console.log("open: accepted"); } catch (e) { console.log("open:", e.constructor.name); }
try { new RegExp(")"); console.log("close: accepted"); } catch (e) { console.log("close:", e.constructor.name); }
try { new RegExp("\\p", "u"); console.log("bare \\p: accepted"); } catch (e) { console.log("bare \\p:", e.constructor.name); }
console.log("esc:", /\[/u.test("["), /\]/u.test("]"), /\//u.test("/"), /\cA/u.test("\x01"));

// empty groups mint as empty-matching atoms
const e1 = /b()/.exec("abc");
console.log("empty group:", e1.length, JSON.stringify(e1[0]), JSON.stringify(e1[1]));
console.log("empty replace:", "abc".replace(/b()/, "-"), JSON.stringify("abc".replace(/(?:)/g, "-")));
console.log("empty split:", "abc".split(/(?:)/).join(","));

// the @@-methods and the lastIndex law (exec/test/replace/search drive it)
const r = /b/g;
console.log("match:", JSON.stringify(r[Symbol.match]("aab")), r.lastIndex);
console.log("exec li:", (() => { const re = /a/g; re.exec("aa"); re.exec("aa"); return re.exec("aa"); })() === null ? 0 : -1);
console.log("search:", /b/[Symbol.search]("abc"), /x/[Symbol.search]("abc"));
console.log("replace:", "abc abc".replace(/b/, "[$]"), /b/[Symbol.replace]("abc abc", "[$]"));
console.log("split:", JSON.stringify("a,b,,c".split(/,/)), JSON.stringify(/,/[Symbol.split]("a,b,,c", 2)));
console.log("sticky split:", JSON.stringify("abaXa".split(/a/y)));
console.log("global replace:", "aab".replace(/a/g, "x"));

// the rep ceiling is invisible below it
console.log("clamp:", /b{3}/.test("bbb"), /b{0,4096}/.test("bbb"));
