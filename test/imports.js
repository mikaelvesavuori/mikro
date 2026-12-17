import crypto from "node:crypto";
import { createHash } from "node:crypto";
import fs, { readFileSync, existsSync } from "node:fs";
import path from "node:path";
import bareCrypto from "crypto";
import barePath from "path";

console.log("ns hash:", typeof crypto.createHash);
console.log("ns digest:", crypto.createHash("sha256").update("x").digest("hex").length);
console.log("named:", createHash("sha256").update("y").digest("hex").length);
console.log("fs ns:", typeof fs.writeFileSync, typeof fs.existsSync);
console.log("readFileSync is fn:", typeof readFileSync);
console.log("existsSync works:", typeof existsSync("."));
console.log("path ns:", path.join("a", "b"), path.extname("f.txt"));
console.log("bare crypto:", typeof bareCrypto.createHash);
console.log("bare path:", barePath.join("x", "y"));

// — the literal-builtin dynamic import arm: import() with a
// single literal node:* specifier compiles to the same registry lookup a
// static import makes; at runtime the expression is a promise settled with
// the module namespace (sync-settle unwraps at await, .then runs at loop
// quiescence). Every other shape — computed specifiers, non-builtin
// literals, anything runtime-resolved — is a loud static SyntaxError.
const dynPath = await import("node:path");
console.log("dyn join:", dynPath.join("a", "b"));
const dynOs = await import("node:os");
console.log("dyn platform:", typeof dynOs.platform === "function");
const dynFs = await import("node:fs");
console.log("dyn readOK:", typeof dynFs.readFileSync === "function");
const reused = import("node:os");
console.log("dyn reused:", (await reused).platform().length > 0);
async function dynFn() {
  const q = await import("node:url");
  return typeof q.URL === "function";
}
console.log("dyn infn:", await dynFn());
const dynArrow = async () => (await import("node:path")).delimiter;
console.log("dyn arrow:", JSON.stringify(dynArrow()));
// the .then probe sits after the last await-bearing statement on purpose:
// mikro's await of a settled promise continues synchronously (deviation
// #18's pinned remainder), so a then registered before a later await runs
// after all of it, where node's deferred await-continuations let it run
// between. With no await following the registration, both runtimes run
// the job in the end-of-script drain — node-byte-identical again.
import("node:path").then((p) => console.log("dyn then:", p.join("x", "y")));
// loud-only pins (node accepts the runtime shapes; mikro rejects per
// — boundary-classified in the t262 runner, never silent):
// import(variable) -> SyntaxError: dynamic import is not in the Mikro profile — only a single literal builtin specifier is accepted...
// import("./local.mjs") -> SyntaxError: './local.mjs' is not a builtin module...
// import("node:path", "x") -> SyntaxError: dynamic import takes exactly one literal specifier
