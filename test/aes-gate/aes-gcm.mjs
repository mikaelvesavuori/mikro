// aes-gate — the aes-256-gcm twin: mikro vs node, byte-identical.
// mikro ships node:crypto's AES-256-GCM cipher family (src/runtime/modules.c)
// with no test exercising it — the coverage union measured
// src/crypto/aes.c at 0.00%. This gate closes that the same way the other
// twins close theirs: one deterministic script, both engines, byte-diff.
// Covers the shipped surface: createCipheriv/createDecipheriv
// (aes-256-gcm), Cipher/Decipher.update/final, getAuthTag/setAuthTag
// and setAAD (including the node-true AAD-append law, the utf8-string
// acceptance set, and the state refusal once data has flowed). No key
// derivation (scryptSync has its own coverage via the corpus).
// Covers the three surface laws that byte-parity requires:
// 1. Cipher/Decipher.final() emits the deferred partial
// block (every non-16-multiple payload keeps its tail bytes).
// 2. aes-256-gcm rejected non-96-bit IVs (node accepts any length
// >= 1 via the SP 800-38D §7.1 GHASH-derived J0; mikro now does
// the same).
// 3. m_cipher_new wiped the cipher node's GcNode header with a
// blanket memset, truncating the GC node chain.
// The truncated-tag rejection is node-true in class and message
// (TypeError "Invalid authentication tag length: N").
import { createDecipheriv, createCipheriv } from "node:crypto";

const eq = (a, b) => a.length === b.length && a.toString("hex") === b.toString("hex");

const key = Buffer.from("0123456789abcdef0123456789abcdef", "utf8"); // 32 bytes
const iv = Buffer.from("00112233445566778899aabb", "hex"); // 12 bytes — the 96-bit path

// --- round trip, three payload shapes (empty, block-aligned, ragged) ---
const payloads = [Buffer.from("", "utf8"), Buffer.from("0123456789abcdef", "utf8"), Buffer.from("the quick brown fox jumps over the lazy dog — mikro".repeat(37), "utf8")];
for (const [i, payload] of payloads.entries()) {
  const c = createCipheriv("aes-256-gcm", key, iv);
  const ct = Buffer.concat([c.update(payload), c.final()]);
  const tag = c.getAuthTag();
  const d = createDecipheriv("aes-256-gcm", key, iv);
  const part = d.update(ct);
  d.setAuthTag(tag);
  const pt = Buffer.concat([part, d.final()]);
  console.log(`roundtrip[${i}] len=${payload.length} ct=${ct.toString("hex").slice(0, 32)} tag=${tag.toString("hex")} ok=${eq(pt, payload)}`);
}

// --- streaming: the same payload split at awkward cuts, one cipher ---
const cuts = [1, 7, 64, 3, 1000];
{
  const payload = Buffer.from("streaming aes-256-gcm payload that crosses many block boundaries".repeat(64));
  const oneShot = createCipheriv("aes-256-gcm", key, iv);
  const ct1 = Buffer.concat([oneShot.update(payload), oneShot.final()]);
  const streamed = createCipheriv("aes-256-gcm", key, iv);
  const parts = [];
  let at = 0, i = 0;
  while (at < payload.length) {
    const n = cuts[i % cuts.length];
    parts.push(streamed.update(payload.subarray(at, at + n)));
    at += n; i++;
  }
  parts.push(streamed.final());
  const ct2 = Buffer.concat(parts);
  console.log(`streaming ct-match=${eq(ct1, ct2)} tag-match=${eq(oneShot.getAuthTag(), streamed.getAuthTag())}`);
}

// --- authentication failures: tampered tag and tampered ciphertext ---
for (const [name, tamper] of [
  ["tag-bit-flip", (ct, tag) => { const t = Buffer.from(tag); t[0] ^= 0x01; return [ct, t]; }],
  ["ct-bit-flip", (ct, tag) => { const c = Buffer.from(ct); c[c.length - 1] ^= 0x80; return [c, tag]; }],
  ["truncated-tag", (ct, tag) => [ct, tag.subarray(0, 15)]],
]) {
  const c = createCipheriv("aes-256-gcm", key, iv);
  const ct = Buffer.concat([c.update("authenticate me"), c.final()]);
  const tag = c.getAuthTag();
  const [ctBad, tagBad] = tamper(ct, tag);
  try {
    const d = createDecipheriv("aes-256-gcm", key, iv);
    d.update(ctBad);
    d.setAuthTag(tagBad);
    d.final();
    console.log(`${name}: NO-THROW`);
  } catch (e) {
    console.log(`${name}: threw ${e.constructor.name}`);
  }
}

// --- argument validation shape (names, not messages) ---
const cases = [
  ["31-byte key", () => createCipheriv("aes-256-gcm", Buffer.from("00".repeat(31), "hex"), iv)],
  ["0-byte iv", () => createCipheriv("aes-256-gcm", key, Buffer.from("", "utf8"))],
  ["wrong algo", () => createCipheriv("aes-128-gcm", key, iv)],
  ["decipher 31-byte key", () => createDecipheriv("aes-256-gcm", Buffer.from("00".repeat(31), "hex"), iv)],
];
// non-96-bit IVs are Node-true here too (SP 800-38D §7.1 GHASH-derived J0)
for (const len of [1, 8, 13, 16, 32]) {
  const c = createCipheriv("aes-256-gcm", key, Buffer.from("07".repeat(len), "hex"));
  const ct = Buffer.concat([c.update("iv-length probe"), c.final()]);
  const d = createDecipheriv("aes-256-gcm", key, Buffer.from("07".repeat(len), "hex"));
  const part = d.update(ct);
  d.setAuthTag(c.getAuthTag());
  const pt = Buffer.concat([part, d.final()]);
  console.log(`iv[${len}] roundtrip=${pt.toString() === "iv-length probe"}`);
}
for (const [name, fn] of cases) {
  try { fn(); console.log(`${name}: NO-THROW`); } catch (e) { console.log(`${name}: ${e.constructor.name}`); }
}

// --- setAuthTag twice and final-again shape ---
{
  const c = createCipheriv("aes-256-gcm", key, iv);
  const ct = Buffer.concat([c.update("once"), c.final()]);
  const tag = c.getAuthTag();
  const d = createDecipheriv("aes-256-gcm", key, iv);
  d.update(ct);
  d.setAuthTag(tag);
  try { d.setAuthTag(tag); console.log("setAuthTag-twice: NO-THROW"); } catch (e) { console.log(`setAuthTag-twice: ${e.constructor.name}`); }
  d.final();
  try { d.final(); console.log("final-twice: NO-THROW"); } catch (e) { console.log(`final-twice: ${e.constructor.name}`); }
}

// --- getAuthTag before final (both engines: throws) ---
{
  const c = createCipheriv("aes-256-gcm", key, iv);
  c.update("pending");
  try { c.getAuthTag(); console.log("tag-before-final: NO-THROW"); } catch (e) { console.log(`tag-before-final: ${e.constructor.name}`); }
}

// --- wrong key decrypts to an auth failure, not garbage output ---
{
  const c = createCipheriv("aes-256-gcm", key, iv);
  const ct = Buffer.concat([c.update("secret"), c.final()]);
  const tag = c.getAuthTag();
  const wrongKey = Buffer.from("fedcba9876543210fedcba9876543210", "utf8");
  try {
    const d = createDecipheriv("aes-256-gcm", wrongKey, iv);
    d.update(ct);
    d.setAuthTag(tag);
    d.final();
    console.log("wrong-key: NO-THROW");
  } catch (e) {
    console.log(`wrong-key: ${e.constructor.name}`);
  }
}

// --- setAAD: the additional-authenticated-data input (both engines) ---
{
  const c = createCipheriv("aes-256-gcm", key, iv);
  console.log(`aad-chaining: ${c.setAAD(Buffer.from("additional authenticated data")) === c}`);
  const ct = Buffer.concat([c.update("payload with aad"), c.final()]);
  const tag = c.getAuthTag();
  const good = createDecipheriv("aes-256-gcm", key, iv);
  good.setAAD(Buffer.from("additional authenticated data"));
  good.setAuthTag(tag);
  const pt = Buffer.concat([good.update(ct), good.final()]);
  console.log(`aad-roundtrip: ok=${pt.toString() === "payload with aad"}`);
  const bad = createDecipheriv("aes-256-gcm", key, iv);
  bad.setAAD(Buffer.from("additional authenticated datb"));
  bad.setAuthTag(tag);
  try {
    Buffer.concat([bad.update(ct), bad.final()]);
    console.log("aad-wrong: NO-THROW");
  } catch (e) { console.log(`aad-wrong: ${e.constructor.name}`); }
  // the AAD rides the tag only — the keystream is unchanged
  const plain = createCipheriv("aes-256-gcm", key, iv);
  const ctPlain = Buffer.concat([plain.update("payload with aad"), plain.final()]);
  console.log(`aad-ct-match: ${eq(ctPlain, ct)}`);
  console.log(`aad-tag-differs: ${!eq(plain.getAuthTag(), tag)}`);
  // node-true: a repeated setAAD appends to the AAD stream
  const t1 = createCipheriv("aes-256-gcm", key, iv);
  t1.setAAD(Buffer.from("first"));
  t1.setAAD(Buffer.from("second"));
  const ctT = Buffer.concat([t1.update("x"), t1.final()]);
  const dT = createDecipheriv("aes-256-gcm", key, iv);
  dT.setAAD(Buffer.from("firstsecond"));
  dT.setAuthTag(t1.getAuthTag());
  const ptT = Buffer.concat([dT.update(ctT), dT.final()]);
  console.log(`aad-append: ${ptT.toString() === "x"}`);
  // setAAD returns the cipher and accepts utf8 strings and Uint8Arrays
  const s2 = createCipheriv("aes-256-gcm", key, iv);
  console.log(`aad-string: ${s2.setAAD("utf8 aad") === s2}`);
  const ta = createCipheriv("aes-256-gcm", key, iv);
  ta.setAAD(new Uint8Array([1, 2, 3, 4]));
  const ctTa = Buffer.concat([ta.update("ta"), ta.final()]);
  const dTa = createDecipheriv("aes-256-gcm", key, iv);
  dTa.setAAD(new Uint8Array([1, 2, 3, 4]));
  dTa.setAuthTag(ta.getAuthTag());
  const ptTa = Buffer.concat([dTa.update(ctTa), dTa.final()]);
  console.log(`aad-u8: ${ptTa.toString() === "ta"}`);
  // the state refuses once data has flowed or the object is finalized
  const after = createCipheriv("aes-256-gcm", key, iv);
  after.update("data");
  try { after.setAAD(Buffer.from("x")); console.log("aad-after-update: NO-THROW"); } catch (e) { console.log(`aad-after-update: ${e.constructor.name}`); }
  const fin = createCipheriv("aes-256-gcm", key, iv);
  fin.update("data"); fin.final();
  try { fin.setAAD(Buffer.from("x")); console.log("aad-after-final: NO-THROW"); } catch (e) { console.log(`aad-after-final: ${e.constructor.name}`); }
  // AAD composes with the non-96-bit IV (GHASH-derived J0) path
  const c2 = createCipheriv("aes-256-gcm", key, Buffer.from("07".repeat(13), "hex"));
  c2.setAAD(Buffer.from("iv13 aad"));
  const ct2 = Buffer.concat([c2.update("payload"), c2.final()]);
  const d2 = createDecipheriv("aes-256-gcm", key, Buffer.from("07".repeat(13), "hex"));
  d2.setAAD(Buffer.from("iv13 aad"));
  d2.setAuthTag(c2.getAuthTag());
  const pt2 = Buffer.concat([d2.update(ct2), d2.final()]);
  console.log(`aad-iv13: ${pt2.toString() === "payload"}`);
}
