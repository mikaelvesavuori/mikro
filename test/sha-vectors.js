// sha-vectors — the differential gate for the hardware SHA paths (// rung 1). Draws deterministic pseudo-random buffers of every length
// 0..600, plus structured multi-block and streaming shapes, and prints
// one digest per line. The gate runs this file twice through the same
// binary — default (hardware dispatch) and MIKRO_SHA_SOFT=1 (the portable
// FIPS core) — and byte-diffs the transcripts. On x86 runners with
// SHA-ni and on arm64 with the crypto extensions that differential is
// exactly hardware-vs-portable; the crypto corpus pins both against
// node independently.
import { createHash } from "node:crypto";

const out = [];
const mk = (seed) => {
  let s = seed;
  return () => (s = (s * 1103515245 + 12345) & 0x7fffffff) >>> 0;
};
const rnd = mk(42);
const hx = (b) => b.toString(16).padStart(2, "0");

for (let len = 0; len <= 600; len++) {
  let hexStr = "";
  for (let i = 0; i < len; i++) hexStr += hx(rnd() % 256);
  out.push(createHash("sha256").update(Buffer.from(hexStr, "hex")).digest("hex"));
}
out.push(createHash("sha256").update("z".repeat(100000)).digest("hex"));
out.push(createHash("sha256").update("x".repeat(64)).digest("hex"));
out.push(createHash("sha256").update("x".repeat(65)).digest("hex"));
out.push(createHash("sha256").update("x".repeat(63)).digest("hex"));
for (const total of [128, 129, 200, 1023]) {
  const s = "q".repeat(total);
  for (const cuts of [[1, 63], [64, 64], [17, 3, 97, 16], [65, 1]]) {
    const h = createHash("sha256");
    let at = 0;
    let i = 0;
    while (at < total) {
      const n = cuts[i % cuts.length];
      h.update(s.slice(at, at + n));
      at += n;
      i++;
    }
    out.push(h.digest("hex"));
  }
}
for (const d of out) console.log(d);
