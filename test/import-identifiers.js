// minified-identifier corpus — esbuild under identifier minification
// emits `as`/`satisfies`/`from` as ordinary binding names. mikro used to
// treat them as contextual keywords and silently dropped the binding
// (ReferenceError at module evaluation). They are identifiers everywhere.
import as from "node:crypto";
import from from "node:path";
import satisfies from "node:os";
import { createHash as asHash, createHash as satisfiesHash, createHash as fromHash } from "node:crypto";

console.log("default as:", typeof as);
console.log("default from:", typeof from);
console.log("default satisfies:", typeof satisfies);
console.log("named asHash:", typeof asHash);
console.log("named satisfiesHash:", typeof satisfiesHash);
console.log("named fromHash:", typeof fromHash);
console.log("digest:", as.createHash("sha256").update("k").digest("hex").length);
console.log("from.join:", typeof from.join, "satisfies.platform:", typeof satisfies.platform);
