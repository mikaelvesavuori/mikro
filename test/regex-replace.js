const escapeRx = /[.*+?^${}()|[\]\\]/g;
console.log("a.b+c d e(f)".replace(escapeRx, "\\$&"));
console.log("plain".replace(escapeRx, "\\$&"));
console.log("a.a.a".replace(/\./, "-"));
console.log("a.a.a".replace(/\./g, "-"));
console.log("aa bb cc".replace(/(aa) (bb)/g, "[$2|$1]"));
console.log("a1b2".replace(/([a-z])([0-9])/g, "$&&"));
console.log("a.b".replace(/\./g, "$$"));
console.log("aXbXc".replace(/X/g, "[$`|$']"));
console.log("abc".replace(/b*/g, "-"));
console.log("AaA".replace(/a/gi, "x"));
console.log("abc".replace(/c|$/g, "-"));
const re = new RegExp("^a.c$");
console.log(re.test("abc"), re.test("xabc"), re.source, re.flags);
console.log(/b(c)/.exec("abc")[1], /f()/.exec("abc") === null);
const re2 = new RegExp("^a.c$", "i");
console.log(re2.test("ABC"), re2.flags, new RegExp(re2).source);
try { new RegExp("(["); console.log("no error"); } catch (e) { console.log(e instanceof SyntaxError); }
try { new RegExp("x", "u"); console.log("no error"); } catch (e) { console.log(e instanceof SyntaxError); }
