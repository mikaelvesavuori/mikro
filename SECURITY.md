# Security Policy

## Supported Versions

Mikro is pre-release (pre-1.0) and has not been independently audited. It is safer, not more secure: refusals are loud errors at the exact line, and no injected string is ever code. TLS is out of scope entirely — Mikro contains no TLS; `https://` rides the `MIKRO_HTTPS_MAP` loopback sidecar, and the forwarder owns TLS (audit it there). `MIKRO_DNS_SERVER` is a test hook, not a policy knob; treat anyone who can set env as trusted.

| Version | Supported          |
| ------- | ------------------ |
| 1.x.x   | :white_check_mark: |
| 0.x.x   | :x:                |

Do not use Mikro for production secrets, regulated data, or hostile multitenancy until 1.0 or a commissioned audit. No version gets security backports, and no security updates are guaranteed for 0.x.

## Reporting a Vulnerability

Use GitHub's **private vulnerability reporting** (Security tab → "Report a vulnerability"). If that is unavailable to you, open a minimal public issue with as little detail as possible and say it is security-relevant; we will move to a private channel.

Include the bundle or snippet, the mikro commit hash, and Node 26's output if it is a behavioral divergence. Proof of the vulnerability and, ideally, a mitigation strategy help a lot.

No bounty. We commit to: acknowledgement within 72 hours, a fix or a named deviation in `docs/deviations.md`, and credit in the release notes if you want it.
