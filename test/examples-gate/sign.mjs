// examples-gate helper — prints "sha256=<hmac>" for the body on stdin,
// keyed by WEBHOOK_SECRET (defaulting to the demo constant baked into
// examples/todo-notes/todo-notes.mjs). Kept as a file so the Makefile recipe
// stays free of shell quoting acrobatics; run under node (the oracle).
import { createHmac } from "node:crypto";
const chunks = [];
process.stdin.on("data", (c) => chunks.push(c));
process.stdin.on("end", () => {
  const secret = process.env.WEBHOOK_SECRET || "insecure-demo-secret";
  console.log("sha256=" + createHmac("sha256", secret).update(Buffer.concat(chunks)).digest("hex"));
});
