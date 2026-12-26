// The mikrosign demand driver — census twin. Runs the real
// esbuild bundle (vendored at test/vendor/mikrosign.mjs). The bundle
// opens with `import * as crypto from "node:crypto"` (esbuild keeps
// namespace imports for external builtins) — the twin that pulled the
// star form into the profile. The verify path rides createHmac +
// crypto.timingSafeEqual, which the census carries. Only ages and
// booleans print — the signatures are timestamp-dependent and never
// appear in the transcript; the roundtrip is deterministic because
// sign() and verify() share one `signed` object.
const s = new MikroSign("top secret", { algorithm: "sha256", maxTimestampAgeMs: 300000 });
const signed = s.sign("POST", "/api/x", { a: 1 });
console.log("shape:", typeof signed.timestamp === "number", /^[0-9a-f]{64}$/i.test(signed.signature), signed.signature.length);
console.log("verify:", s.verify("POST", "/api/x", { a: 1 }, signed.timestamp, signed.signature));
console.log("verify-tamper:", s.verify("POST", "/api/x", { a: 2 }, signed.timestamp, signed.signature));
console.log("verify-wrongpath:", s.verify("POST", "/api/y", { a: 1 }, signed.timestamp, signed.signature));
console.log("verify-future:", s.verify("POST", "/api/x", { a: 1 }, signed.timestamp + 400000, signed.signature));
console.log("verify-badsig:", s.verify("POST", "/api/x", { a: 1 }, signed.timestamp, "zz"));
console.log("verify-nonts:", s.verify("POST", "/api/x", { a: 1 }, "nope", signed.signature));
try { new MikroSign(""); console.log("secret: no-throw"); } catch (e) { console.log("secret:", e.message); }
try { new MikroSign("  "); console.log("ws: no-throw"); } catch (e) { console.log("ws:", e.message); }
// body-as-string shape: sign with a pre-stringified body
const s2 = new MikroSign("k2");
const sg2 = s2.sign("GET", "/p", JSON.stringify({ q: 7 }));
console.log("strbody:", s2.verify("GET", "/p", JSON.stringify({ q: 7 }), sg2.timestamp, sg2.signature));
