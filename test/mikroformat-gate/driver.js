// The mikroformat demand driver — census twin. Runs the
// real esbuild bundle (vendored at test/vendor/mikroformat.mjs)
// through the number/word-formatting faces. The twin found the
// for-in-over-nullish law (its toNormalized path with an unpassed
// schema rode `for (const k in undefined)`, which threw in micro
// instead of the spec's silent zero iterations) and the Date
// number-argument mint (its unix converter is new Date(value).getTime()).
// toCurrency rides Intl.NumberFormat — the standing Tier-4 refusal —
// and stays outside the gate; docs/deviations.md prices it.
const f = new MikroFormat();
console.log("int:", f.toInteger("3.7"), f.toInteger(3.99), f.toInteger(-3.2), f.toInteger("nope"));
console.log("dec:", f.toDecimal(3.14159), f.toDecimal(3.14159, 1), f.toDecimal("2.5"));
console.log("bool:", f.toBoolean("true"), f.toBoolean("false"), f.toBoolean(1), f.toBoolean(0), f.toBoolean("nope"));
console.log("pct:", f.toPercent(0.4567), f.toPercent(0.4567, 1), f.toPercent(1.5), f.toPercent(45.67, 0));
console.log("slug:", f.toSlug("Hello World of Micro!"), f.toSlug(42));
console.log("camel:", f.toCamelCase("hello world"), f.toCamelCase("already_camel"));
console.log("snake:", f.toSnakeCase("hello world"), f.toSnakeCase("AlreadyCamel"));
console.log("title:", f.toTitleCase("hello world of micro"));
console.log("string:", f.toString(3.5), f.toString("str"), f.toString({ a: 1 }), f.toString(undefined));
console.log("json:", f.toJSON('{"q":1}'), f.toJSON("nope") === undefined ? "undef" : "?");
console.log("norm:", JSON.stringify(f.toNormalized("Hello  World")));
// the nullish for-in's own output row: unpassed schema -> keep -> value
console.log("norm-undef:", JSON.stringify(f.toNormalized(undefined, undefined)) === undefined ? "?" : "keep");
