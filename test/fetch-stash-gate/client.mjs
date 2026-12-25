// mikro-only golden client — the completed-body stash.
// A body nobody consumed must not pin a body slot: the bytes move to a
// GC-managed Buffer on the Response at completion and the C slot is
// released. The faces serve from the stash when "bi"/"b" are cleared.
// Determinism: tiny immediate bodies + a settle sleep guarantee the
// wire is already done before the face is called.
const base = "http://127.0.0.1:29497";
const dec = new TextDecoder();
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

async function main() {
  // 40 unconsumed fire-and-forget fetches — then a consumed one.
  // Before the stash this drained the body pool and the last line
  // failed with "too many concurrent bodies".
  const ps = [];
  for (let i = 0; i < 40; i++) ps.push(fetch(base + "/cl"));
  const rs = await Promise.allSettled(ps);
  let fulfilled = 0;
  for (const r of rs) if (r.status === "fulfilled") fulfilled++;
  console.log("unconsumed:", fulfilled, "/ 40");
  const t1 = await (await fetch(base + "/cl")).text();
  console.log("after unconsumed:", t1);

  // late faces — the body completes (settle sleep), THEN the face runs:
  // the bd path serves from the stash
  const r2 = await fetch(base + "/json");
  await sleep(5);
  console.log("late text:", await r2.text());

  const r3 = await fetch(base + "/json");
  await sleep(5);
  console.log("late json:", JSON.stringify(await r3.json()));

  const r4 = await fetch(base + "/cl");
  await sleep(5);
  console.log("late ab:", dec.decode(await r4.arrayBuffer()));

  const r5 = await fetch(base + "/utf8");
  await sleep(5);
  console.log("late utf8:", await r5.text());

  const r6 = await fetch(base + "/empty");
  await sleep(5);
  console.log("late empty:", JSON.stringify(await r6.text()));

  // the stash keeps byte-per-unit fidelity for the iterator
  const r7 = await fetch(base + "/utf8");
  await sleep(5);
  let joined = "";
  for await (const c of r7.body) joined += dec.decode(c);
  console.log("stash iter:", joined);

  // the reader lock, both directions (deterministic: completion
  // guaranteed by the sleep)
  const r8 = await fetch(base + "/cl");
  await sleep(5);
  for await (const c of r8.body) { /* consume fully */ }
  try { await r8.text(); console.log("text after iter: no error (WRONG)"); }
  catch (e) { console.log("text after iter:", e.name); }

  const r9 = await fetch(base + "/cl");
  await sleep(5);
  await r9.text();
  try { for await (const c of r9.body) { /* consume */ } console.log("iter after text: no error (WRONG)"); }
  catch (e) { console.log("iter after text:", e.name); }

  // same-face re-consumption stays allowed (mikro's law)
  const r10 = await fetch(base + "/cl");
  await sleep(5);
  console.log("double text:", await r10.text(), "|", await r10.text());

  // node's body-face law: text()/json()/arrayBuffer() always return
  // real promises — including the stash path (body already complete)
  const r11 = await fetch(base + "/json");
  await sleep(5);
  const pj = r11.json();
  console.log("json face:", typeof pj, pj instanceof Promise,
              "then:", typeof pj.then, "catch:", typeof pj.catch, "finally:", typeof pj.finally);
  const r12 = await fetch(base + "/cl");
  await sleep(5);
  const pt = r12.text();
  console.log("text face:", typeof pt, pt instanceof Promise,
              "then:", typeof pt.then, "catch:", typeof pt.catch, "finally:", typeof pt.finally);
  const r13 = await fetch(base + "/cl");
  await sleep(5);
  const pa = r13.arrayBuffer();
  console.log("ab face:", typeof pa, pa instanceof Promise,
              "then:", typeof pa.then, "catch:", typeof pa.catch, "finally:", typeof pa.finally);
  console.log("json via then:", JSON.stringify(await pj));
}
main().catch((e) => console.log("FATAL:", e && e.message));
