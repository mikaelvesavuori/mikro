// The sidecar-gate refusal arm (mikro-only pin, run without
// MIKRO_HTTPS_MAP): fail-closed, the loud family. The no-map
// refusal's example embeds the requested host — deterministic per
// row; the scheme row is the precise non-https profile text.

const show = async (k, p) => {
  try {
    const r = await p;
    console.log(k + ": " + r.status + " (UNEXPECTED)");
  } catch (e) {
    console.log(k + ": REFUSED " + e.message);
  }
};

await show("refuse-nomap", fetch("https://mapped.test/x"));
await show("refuse-nomap-other", fetch("https://api.different.example/v1"));
await show("refuse-scheme", fetch("ftp://127.0.0.1/pub/x"));
