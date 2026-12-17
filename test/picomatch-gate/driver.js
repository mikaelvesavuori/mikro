// The picomatch driver.
const say = (k, v) => console.log(k + ": " + v);
// picomatch v4: the glob engine behind vite/micromatch lineage —
// pattern compilation to source-backed RegExp, brace expansion,
// character classes, extglib-ish stars, negations, options.
say("lit", LIB_default.isMatch("abc", "abc"), LIB_default.isMatch("abc", "abd"));
say("star", LIB_default.isMatch("a/b/c", "*.js"), LIB_default.isMatch("a/b.js", "**/*.js"));
say("glob-star", LIB_default.isMatch("deep/x/y.js", "**/*.js"), LIB_default.isMatch("x.js", "*.js"));
say("dot-opt", LIB_default.isMatch(".hidden", "*"), LIB_default.isMatch(".hidden", "*", { dot: true }));
say("qmark", LIB_default.isMatch("ab", "?b"), LIB_default.isMatch("xy", "?b"));
say("braces", LIB_default.isMatch("a.js", "{a,b}.js"), LIB_default.isMatch("b.js", "{a,b}.js"), LIB_default.isMatch("c.js", "{a,b}.js"));
say("seq", LIB_default.isMatch("a1", "a{1..3}"), LIB_default.isMatch("a5", "a{1..3}"));
say("alpha-seq", LIB_default.isMatch("b", "a{b..c}"));
say("bracket", LIB_default.isMatch("b", "[abc]"), LIB_default.isMatch("x", "[abc]"));
say("neg", LIB_default.isMatch("foo", "!foo"), LIB_default.isMatch("bar", "!foo"));
say("extglob", LIB_default.isMatch("foo.js", "+(a).js"), LIB_default.isMatch("aaa.js", "+(a).js"));
say("test", (() => { const re = LIB_default.makeRe("**/*.js"); const r1 = LIB_default.test("x/b.js", re); return r1.isMatch + "|" + (r1.match ? "has-match" : "no-match"); })());
say("makeRe", (() => { const re = LIB_default.makeRe("*.js"); return re instanceof RegExp ? "regexp" : "?"; })());
say("matcher-fn", LIB_default("*.js")("gate.js"), LIB_default("*.js")("gate.ts"));
say("false-anchored", LIB_default.isMatch("sub/gate.js", "gate.js", { strictBrackets: undefined }));
