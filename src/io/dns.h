#ifndef MIKRO_DNS_H
#define MIKRO_DNS_H

#include "object.h"
#include "value.h"
#include "vm.h"

/* Test hook: MIKRO_DNS_SERVER="a.b.c.d[:port]" overrides the
 * resolver (default /etc/resolv.conf, port 53). Used by the
 * dns-gate against a loopback stub; see src/dns.c. */
/* The blocking DNS resolver slice — node:dns promises. Measured surface:
 * `dns.promises.resolveMx(hostname)` only (MolnOS SMTP path, MX existence
 * check). Binding design notes:
 *
 * - Blocking I/O, inline settlement: like fs/promises and fetch, the
 * query runs inline during the call and the returned promise is
 * already settled (`await` assimilates). No event-loop interaction.
 * - Resolver: the first `nameserver` IPv4 entries from /etc/resolv.conf
 * (up to two), queried in order; if the file is unreadable or lists
 * nothing, falls back to 127.0.0.1 (fail-safe, no unexpected egress).
 * No search-domain expansion (the qname is queried as given), no
 * EDNS, no DNSSEC, no IPv6 resolvers (mikro's net tier is IPv4-only),
 * no TCP retry (a truncated answer rejects with ETRUNC, documented).
 * - NXDOMAIN → ENOTFOUND, nodata → ENODATA, SERVFAIL/EREFUSED/other
 * rcode → ESERVFAIL, query timeout (5 s) → ETIMEOUT, malformed
 * response → ESERVFAIL. All are rejections carrying .code; resolveMx
 * never throws synchronously (only a non-string argument throws,
 * per the spec's argument-type carve-out).
 * - Records: array of {exchange, priority} (own enumerable props,
 * priority is a number) — Node's shape exactly. Exchange hostnames
 * carry no trailing dot. RRs are collected without CNAME chasing
 * (owner-name filtering is not applied; any MX RR in the answer
 * counts — correct for the measured truthy-array use, documented).
 * - in class only, MX (type 15) only. Everything else in node:dns
 * (lookup, resolve4/6, reverse, family, setServers, …) is not in the
 * slice.
 */

const MNativeEntry* m_dns_promises_natives(uint32_t* count);

#endif
