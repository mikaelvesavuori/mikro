// minified-identifier corpus, namespace arm — `import * as as`,
// `import * as satisfies`, `import * as from` bind the namespace object
// to an ordinary identifier (see import-identifiers.js).
import * as as from "node:crypto";
import * as satisfies from "node:os";
import * as from from "node:path";

console.log("namespace as:", typeof as.createHash);
console.log("namespace satisfies:", typeof satisfies.platform);
console.log("namespace from:", typeof from.join);
console.log("ns digest:", as.createHash("sha256").update("k").digest("hex").length);
