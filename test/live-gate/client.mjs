// The live-gate client — run under both engines against both server
// arms; all transcripts must byte-agree (server-engine x
// client-engine, content-only rows: status, content-type, framing,
// body — wire arrival timing never reaches the transcript).
const show = async (k) => {
  const r = await fetch("http://127.0.0.1:3008" + k);
  const ct = r.headers.get("content-type") || "";
  const te = r.headers.get("transfer-encoding") || "none";
  console.log(k + ": " + r.status + " | " + ct + " | " + te +
              " | " + JSON.stringify(await r.text()));
};
await show("/buf");
await fetch("http://127.0.0.1:3008/live").then(async (r) => {
  console.log("/live: " + r.status + " | " + (r.headers.get("content-type") || "") +
              " | " + (r.headers.get("transfer-encoding") || "none") +
              " | " + (r.headers.get("x-mark") || "?") +
              " | " + JSON.stringify(await r.text()));
});
await fetch("http://127.0.0.1:3008/live-headers").then(async (r) => {
  console.log("/live-headers: " + r.status + " | " +
              (r.headers.get("transfer-encoding") || "none") +
              " | " + JSON.stringify(await r.text()));
});
console.log("client done");
