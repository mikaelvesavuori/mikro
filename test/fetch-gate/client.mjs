// fetch gate — mikro fetching mikro's HTTP server; prints pinned lines.
const base = "http://127.0.0.1:39499";

async function main() {
  const r1 = await fetch(base + "/json");
  console.log("json status:", r1.status, "ok:", r1.ok, "ct:", r1.headers.get("content-type"));
  console.log("json body:", JSON.stringify(await r1.json()));

  const r2 = await fetch(base + "/echo", { method: "POST", headers: { "Content-Type": "application/json" }, body: '{"msg":"hi"}' });
  console.log("echo status:", r2.status, "body:", await r2.text());

  const r3 = await fetch(base + "/missing");
  console.log("404 status:", r3.status, "ok:", r3.ok, "body:", await r3.text());

  const r4 = await fetch(base + "/status/418");
  console.log("418:", r4.status, "body:", await r4.text());

  const r5 = await fetch(base + "/redirect");
  console.log("redirect:", r5.status, JSON.stringify(await r5.json()));

  const r6 = await fetch(base + "/headers");
  console.log("custom header:", r6.headers.get("x-test-header"), "|", r6.headers.get("X-Test-Header"));

  const r8 = await fetch(base + "/wr");
  console.log("streamed:", r8.status, JSON.stringify(await r8.text()));

  const r9 = await fetch(base + "/user-cl");
  console.log("user-cl:", r9.status, JSON.stringify(await r9.text()));

  const r10 = await fetch(base + "/sse");
  console.log("sse:", r10.status, r10.headers.get("content-type"));
  console.log("sse frames:", JSON.stringify(await r10.text()));

  const r7 = await fetch(base + "/echo", { method: "POST", headers: { "Content-Type": "text/plain" }, body: Buffer.from("payload") });
  console.log("buffer echo:", await r7.text());

  const h = new Headers({ "X-Mixed": "value-one" });
  h.set("x-other", "second");
  console.log("headers:", h.get("x-mixed"), "|", h.get("X-Other"), "|", h.get("missing"));

  const ac = new AbortController();
  ac.abort();
  try {
    await fetch(base + "/json", { signal: ac.signal });
    console.log("abort: no error (WRONG)");
  } catch (e) {
    console.log("abort error name:", e.name);
  }

  try {
    await fetch("http://127.0.0.1:9/nope");
    console.log("refused: no error (WRONG)");
  } catch (e) {
    console.log("refused:", e.name, e.code);
  }
}
main().catch((e) => console.log("FATAL:", e && e.message));
