// The mikrohash demand driver — census twin. Runs the real
// esbuild bundle (vendored at test/vendor/mikrohash.mjs) through the
// package's own API shapes: the encoding family (the 'binary' face is
// a raw Buffer + subarray, which demanded digest('binary'/'latin1')
// and JSON.stringify's Buffer.toJSON), the length laws with their
// anonymous `class extends Error` errors (which demanded the extends
// mint's constructor plant — the twin that found the chain gap's
// remainder), and the getters.
const h = new MikroHash();
console.log("default:", h.hash("hello world"));
console.log("len32:", h.hash("hello world", 32));
console.log("len0:", h.hash("hello world", 0));
h.setEncoding("hex");
console.log("hex:", h.hash("hello world"));
h.setEncoding("base64");
console.log("base64:", h.hash("hello world"));
try { h.setEncoding("nope"); console.log("enc: no-throw"); } catch (e) { console.log("enc:", e.name, "|", String(e).split("\n")[0]); }
const c = new MikroHash({ length: 8, encoding: "binary" });
console.log("binary:", JSON.stringify(c.hash("abc")));
console.log("binary-binary:", typeof c.hash("abc") === "object" ? c.hash("abc").subarray(0, 2).toString("hex") : "?");
try { new MikroHash({ length: 999999999 }); console.log("len: no-throw"); } catch (e) { console.log("len:", e.name, "|", String(e).split("\n")[0]); }
console.log("getters:", typeof h.getLength === "function" ? h.getLength() : h.length ?? "n/a");
