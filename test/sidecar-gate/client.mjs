// The sidecar-gate twin arm — the same driver under node and mikro,
// riding the same sink with the same map. The driver parses
// MIKRO_HTTPS_MAP itself (pure JS, engine-neutral) and rewrites the
// https URL the way the operator's forwarder contract reads; what is
// pinned here is that the request bytes arriving at the sink and the
// responses consumed back are byte-identical between the engines.
// (mikro's native map face — the raw https:// fetch rewritten inside
// the runtime, original Host preserved — is a mikro-only profile
// face; it is pinned in native-ride/native-refuse transcripts.)

// the map grammar, the strict single-entry form the gate controls
const rawMap = (process.env && process.env.MIKRO_HTTPS_MAP) || "";
const eqAt = rawMap.indexOf("=");
let laneBase = "";
let laneName = "";
if (eqAt > 0) {
  laneName = rawMap.slice(0, eqAt);
  const target = rawMap.slice(eqAt + 1);
  const colon = target.lastIndexOf(":");
  const host = target.slice(0, colon);
  const port = target.slice(colon + 1);
  if (/^[0-9]+$/.test(port)) laneBase = "http://" + host + ":" + port;
}
if (!laneBase) {
  console.log("twin: map must be 'host=target:port' (got: '" + rawMap + "')");
} else {
  const ride = async (k, p) => {
    try {
      const r = await p;
      console.log(k + ": " + r.status + " " + (await r.text()));
    } catch (e) {
      console.log(k + ": REFUSED " + String(e.message).slice(0, 96));
    }
  };
  await ride("twin-get", fetch(laneBase + "/echo?a=1", {
    headers: { "x-original-host": laneName },
  }));
  await ride("twin-post", fetch(laneBase + "/echo", {
    method: "POST",
    headers: { "x-original-host": laneName },
    body: "sidecar-lane",
  }));
  await ride("twin-hoplint", fetch(laneBase + "/hoplint"));
  await ride("twin-empty-body", fetch(laneBase + "/echo?z=", {
    method: "POST",
    headers: { "x-original-host": laneName },
    body: "",
  }));
}
