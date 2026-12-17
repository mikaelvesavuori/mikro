// dns-gate — the resolveMx twin: mikro vs node, byte-identical.
// mikro ships node:dns/promises.resolveMx only (MX existence probe;
// everything else in dns/promises is refused by profile law — see
// src/io/dns.h). The coverage union measured src/io/dns.c at 1.49% — this
// gate gives it a real workout against a deterministic loopback stub
// (test/dns-gate/stub.mjs, UDP 127.0.0.1:39489, gate-owned).
// Both engines point at the stub: node via dns.setServers (guarded —
// mikro doesn't ship setServers), mikro via MIKRO_DNS_SERVER (the
// documented test hook, src/io/dns.c).
// Divergence policy: pin what is node-true; name what isn't. mikro's
// REFUSED code is node/c-ares-true (EREFUSED, fixed ); a
// TC-flagged response is out of the twin (mikro: no TCP fallback by
// profile — ETRUNC; node: C-ares retries TCP — different verdicts by
// design, see src/io/dns.h).
import dns from "node:dns";
if (typeof dns.setServers === "function") dns.setServers(["127.0.0.1:39489"]);
const resolveMx = dns.promises.resolveMx;

const cases = [
  "mail.example.test",
  "empty.example.test",
  "nx.example.test",
  "servfail.example.test",
  "refused.example.test",
  "unknown.example.test",
  "Mail.Example.TEST",   // case-insensitive qname
  // not pinned: truncated-response handling — mikro has no TCP fallback
  // by profile law (ETRUNC) while C-ares retries over TCP (here:
  // ECONNREFUSED against a UDP-only stub). Different verdicts by design;
  // documented in src/io/dns.h.
];

for (const host of cases) {
  try {
    const recs = await resolveMx(host);
    const line = recs.map((r) => `${r.priority} ${r.exchange}`).join(",");
    console.log(`${host}: ok ${line}`);
  } catch (e) {
    console.log(`${host}: threw ${e.code}`);
  }
}
