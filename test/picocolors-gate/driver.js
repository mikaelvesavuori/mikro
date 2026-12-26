// The picocolors driver — zero-dep
// ecosystem libraries run under the same twin method as the repo's own
// packages. picocolors (v1.1.1, the vite color engine) is pure string
// formatting: mapping tables,
// ANSI wrapping, hex/rgb conversion — deterministic end to end.
const say = (k, v) => console.log(k + ": " + v);

say("red", JSON.stringify(LIB_default.red("warm")));
say("bold-red", JSON.stringify(LIB_default.bold(LIB_default.red("both"))));
say("wrap", JSON.stringify(LIB_default.bgRed(LIB_default.white(LIB_default.blue("layers")))));
say("reset", JSON.stringify(LIB_default.reset));
say("bright", JSON.stringify(LIB_default.redBright("hi")), JSON.stringify(LIB_default.bgBlueBright("bg")));
say("hidden", JSON.stringify(LIB_default.hidden("g")), JSON.stringify(LIB_default.strikethrough("s")));
say("createColors", (() => { const c2 = LIB_default.createColors(true); return JSON.stringify(c2.blue("x")); })());
say("fn-keys", Object.keys(LIB_default).filter((k) => typeof LIB_default[k] === "function").length);
