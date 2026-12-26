// mikro-only golden client — the queue boundary, pinned byte-for-byte.
// 100 fetches issued synchronously: 16 exchange slots run, 64 park in
// the FIFO queue, 20 are rejected immediately with the profile-bound
// TypeError. Deterministic on any machine (no I/O completes within
// the issuing tick), hence byte-pinned against expected.txt.
const base = "http://127.0.0.1:29496";

async function main() {
  const ps = [];
  for (let i = 0; i < 100; i++) ps.push(fetch(base + "/ok?i=" + i));
  const rs = await Promise.allSettled(ps);
  let fulfilled = 0, rejected = 0, overflow = 0;
  for (const r of rs) {
    if (r.status === "fulfilled") {
      fulfilled++;
    } else {
      rejected++;
      if (r.reason && r.reason.message === "fetch failed: too many concurrent fetches (profile bound)") overflow++;
    }
  }
  console.log("fulfilled:", fulfilled, "rejected:", rejected);
  console.log("overflow errors:", overflow);

  /* abort-while-parked: 20 synchronously-issued fetches — the 20th
   * parks behind the 16 exchange slots; the signal aborts it there */
  const ctrl = new AbortController();
  const ps2 = [];
  for (let i = 0; i < 20; i++) {
    if (i === 19) ps2.push(fetch(base + "/ok?a=1", { signal: ctrl.signal }));
    else ps2.push(fetch(base + "/ok?a=1"));
  }
  ctrl.abort();
  const rs2 = await Promise.allSettled(ps2);
  console.log("abort name:", rs2[19].reason && rs2[19].reason.name ? rs2[19].reason.name : "none");
  let others = 0;
  for (let i = 0; i < 19; i++) if (rs2[i].status === "fulfilled") others++;
  console.log("others:", others, "/ 19");

  /* the process drains cleanly afterwards */
  const r3 = await fetch(base + "/after");
  console.log("after drain:", r3.status);
}
main().catch((e) => console.log("FATAL:", e && e.message));
