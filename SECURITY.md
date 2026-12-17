# Security policy

## Scope and posture — read this first

mikro is a **pre-release engine (pre-version 1.0) that has not been independently audited.**
Its safety story is engineering, not assurance:

- one static binary, zero third-party dependencies — the SBOM is this repository and nothing else
- no `eval` / `new Function` / dynamic code loading, no runtime module resolution — the binary contains only code in this repo
- ASan+UBSan clean over the full conformance corpus and every gate; 200-seed differential fuzzing vs Node; a 43-syscall census
- every known divergence from Node is named in the README's exclusion list and `docs/deviations.md` — loudly, with numbers and tests

## Safer, not more secure

Two different claims. The exclusion list delivers the first, not the second.

**Safer — fail-closed, by removal:**

- no runtime codegen, period: an injected string is never code, and the JIT-spray / W^X surface does not exist because there is no JIT
- no resolver, no dynamic loading: the bundle is the dependency list — mikro freezes the supply chain at build time; it does not vet it
- refusals are loud errors at the exact line — a wrong match would be a bug, not a shortcut
- 43 syscalls: the runtime's behavior is enumerable; Node's surface is not

**Not more secure — risk moved, not gone, and no weathering:**

- TLS is the forwarder's job: the sidecar lives outside the syscall census, the ASan/UBSan gates, and CI — audit it there
- the crypto in `src/crypto/` is the least-weathered code in the binary: OpenSSL is CVE-ridden but has decades of hostile scrutiny; mikro's AES-256-GCM and GC bugs were found late by twin gates — assume siblings
- Node gets industrial fuzzing and security backports; mikro gets this repo's gates and zero audits. Fewer bugs are expected — none are proven

A smaller attack surface is a posture, not an audit.

## Supported versions

| Version | Status |
|---------|--------|
| 0.1.x | development only. No security backports. **Not for production secrets, regulated data, or hostile multitenancy.** |
| < 0.1.0 | none |

## Reporting a vulnerability

Use GitHub's **private vulnerability reporting** (Security tab → "Report a vulnerability") — or
open a minimal public issue if the report is not sensitive. Include: the bundle or snippet, the
mikro commit hash, and Node 26's output if it is a behavioral divergence (the engine's whole
conformance strategy is differential vs Node, so node output is usually the fastest oracle).

No bounty. We commit to: acknowledgement within 72h, a fix or a named deviation in
`docs/deviations.md`, and credit in the release notes if you want it.

## Out of scope (by design, documented)

- **TLS**: mikro contains no TLS. `https://` rides the `MIKRO_HTTPS_MAP` loopback sidecar lane — TLS termination is your forwarder's job; audit it there.
- **DNS**: queries go to the system resolver (`/etc/resolv.conf`), or to `MIKRO_DNS_SERVER` when set. That variable is a test hook for the gate suite — treat anyone who can set env as trusted.
- **Anything another process does**: mikro shares no memory with other processes by construction; its syscalls are census-pinned.

## What we would especially like eyes on

The AES-256-GCM cipher family and the GC's node header contract were both broken and had
zero coverage until a twin gate caught them. Assume siblings exist in uncovered corners and report generously.
