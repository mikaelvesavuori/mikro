// The body-gate client — run under both engines against the same sink.
// the ordering row is this gate's reason to exist: status prints before
// any body byte exists on the wire (settle-point amendment
// of deviation #18 — node's law). Join content only — arrival batch
// boundaries are wire-dependent (the law).
const BASE = "http://127.0.0.1:3012";
const dec = new TextDecoder();
const t = (k, v) => console.log(k + ": " + v);

async function main() {
// 1. the ordering law
{
  const r = await fetch(BASE + "/stream");
  t("order-status", r.status + "|" + r.headers.get("x-mark"));
  let acc = "";
  for await (const c of r.body) acc += dec.decode(c);
  t("order-body", acc);
}
// 2. for-await over a content-length body
{
  const r = await fetch(BASE + "/cl");
  let acc = "";
  for await (const c of r.body) acc += dec.decode(c);
  t("iter-cl", acc);
}
// 3. the buffered faces stay byte-identical (promised now — the same
// await API every driver already used)
t("text", await (await fetch(BASE + "/cl")).text());
t("json", JSON.stringify(await (await fetch(BASE + "/json")).json()));
t("ab", await (async () => {
  const b = await (await fetch(BASE + "/cl")).arrayBuffer();
  return dec.decode(b);
})());
// 4. redirects: the hop's body drains and discards; the follow lands
{
  const r = await fetch(BASE + "/redir");
  t("redirect", r.status + "|" + await r.text());
  const r2 = await fetch(BASE + "/redir", { redirect: "manual" });
  t("redirect-manual", r2.status + "|" + (r2.headers.get("location") || "?"));
}
t("done", ".");
}
await main();
