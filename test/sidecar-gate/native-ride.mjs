// The sidecar-gate native arm (mikro-only pin, run with
// MIKRO_HTTPS_MAP="mapped.test=127.0.0.1:3006"): the raw https://
// fetch rides the lane inside the runtime. The sink's echo proves
// the Host-header law (original authority, port kept unless 443),
// the /hop follow proves the per-hop re-decide law, and the unmapped
// host proves fail-closed. These transcripts are mikro-only profile
// faces — pinned, not node-generated.

const show = async (k, p) => {
  try {
    const r = await p;
    console.log(k + ": " + r.status + " " + (await r.text()));
  } catch (e) {
    console.log(k + ": REFUSED " + e.message);
  }
};

await show("native-get", fetch("https://mapped.test/echo?a=1"));
await show("native-port-keep", fetch("https://mapped.test:8443/echo"));
await show("native-port-trim", fetch("https://mapped.test:443/echo"));
await show("native-hop", fetch("https://mapped.test/hop"));
await show("native-post", fetch("https://mapped.test/echo", {
  method: "POST",
  headers: { "x-mark": "lane" },
  body: "native-lane",
}));
await show("native-unmapped", fetch("https://stranger.test/x"));
