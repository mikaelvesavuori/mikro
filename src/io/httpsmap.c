/* MIKRO_HTTPS_MAP — the loopback TLS-forwarder lane.
 * Consulted only for the https scheme; plain http is untouched. */
#include "httpsmap.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>

/* MIKRO_HTTPS_MAP — the loopback TLS-forwarder lane. The
 * binary still contains no TLS; an https:// hostname maps to a local
 * forwarder, the connection dials the mapped target, and the Host
 * header carries the original authority (port kept unless 443) so one
 * forwarder can route and pin per destination. Fail-closed: without
 * a map, with an unmapped host, or with a malformed map, fetch
 * refuses loudly — never a silent downgrade. Consulted only for the
 * https scheme; plain http fetch is byte-identical with the law. */
#define LANE_MAX_ENTRIES 16

typedef struct {
    char name[256];   /* the outbound hostname, or "*" */
    char host[256];   /* the forwarder (numeric IPv4 or localhost) */
    uint16_t port;
} LaneEntry;

void lane_refusal(char err[1024], const char* fmt, const char* a) {
    snprintf(err, 1024, fmt, a);
}

static int lane_target_valid(const char* host, const char* port) {
    if (strcmp(host, "localhost") != 0) {
        struct in_addr probe;
        if (inet_pton(AF_INET, host, &probe) != 1) return 0; /* DNS law stands */
    }
    char* end = NULL;
    long v = strtol(port, &end, 10);
    return end && *end == '\0' && v >= 1 && v <= 65535;
}

/* returns 1 when the map covers p's hostname (p mutated in place to
 * the mapped http lane, hostHeader receives the original authority);
 * 0 when nothing applied; -1 with err filled for the loud refusals */
int lane_apply(UrlParts* p, char hostHeader[312], char err[1024]) {
    if (strcmp(p->scheme, "https") != 0) return 0; /* caller owns other schemes */
    const char* map = getenv("MIKRO_HTTPS_MAP");
    if (!map || !map[0]) {
        lane_refusal(err,
            "fetch failed: https is outside the Mikro process by design - "
            "map the host to a local TLS forwarder via "
            "MIKRO_HTTPS_MAP, e.g. MIKRO_HTTPS_MAP=%s=127.0.0.1:9443", p->hostname);
        return -1;
    }
    size_t mlen = strlen(map);
    if (mlen > 4096) { lane_refusal(err, "fetch failed: MIKRO_HTTPS_MAP is too long (max 4096)", NULL); return -1; }

    LaneEntry entries[LANE_MAX_ENTRIES];
    int count = 0;
    int wildcard = 0;
    const char* seg = map;
    for (;;) {
        const char* comma = strchr(seg, ',');
        size_t slen = comma ? (size_t)(comma - seg) : strlen(seg);
        if (slen == 0 || count >= LANE_MAX_ENTRIES) {
            lane_refusal(err, "fetch failed: invalid MIKRO_HTTPS_MAP (empty segment or too many entries)", NULL);
            return -1;
        }
        char buf[600];
        if (slen >= sizeof buf) { lane_refusal(err, "fetch failed: invalid MIKRO_HTTPS_MAP (segment too long)", NULL); return -1; }
        memcpy(buf, seg, slen); buf[slen] = '\0';
        char* eq = strchr(buf, '=');
        if (!eq || eq == buf) { lane_refusal(err, "fetch failed: invalid MIKRO_HTTPS_MAP (expected 'host=target:port')", NULL); return -1; }
        *eq = '\0';
        const char* name = buf;
        char* target = eq + 1;
        if (strcmp(name, "*") == 0) {
            if (wildcard) { lane_refusal(err, "fetch failed: invalid MIKRO_HTTPS_MAP (duplicate '*' entry)", NULL); return -1; }
            wildcard = 1;
        } else {
            for (int k = 0; k < count; k++)
                if (strcmp(entries[k].name, name) == 0) {
                    lane_refusal(err, "fetch failed: invalid MIKRO_HTTPS_MAP (duplicate '%s')", name);
                    return -1;
                }
        }
        char* colon = strrchr(target, ':');
        if (!colon) { lane_refusal(err, "fetch failed: invalid MIKRO_HTTPS_MAP (target needs host:port)", NULL); return -1; }
        *colon = '\0';
        const char* tp = colon + 1;
        if (!target[0] || !tp[0]) {
            lane_refusal(err, "fetch failed: invalid MIKRO_HTTPS_MAP (empty host or port)", NULL);
            return -1;
        }
        if (strlen(name) >= sizeof entries[0].name || strlen(target) >= sizeof entries[0].host) {
            lane_refusal(err, "fetch failed: invalid MIKRO_HTTPS_MAP (host or target too long)", NULL);
            return -1;
        }
        if (!lane_target_valid(target, tp)) {
            lane_refusal(err, "fetch failed: invalid MIKRO_HTTPS_MAP (target must be a numeric IPv4 or localhost, port 1-65535)", NULL);
            return -1;
        }
        snprintf(entries[count].name, sizeof entries[0].name, "%s", name);
        snprintf(entries[count].host, sizeof entries[0].host, "%s", target);
        entries[count].port = (uint16_t)strtol(tp, NULL, 10);
        count++;
        if (!comma) break;
        seg = comma + 1;
    }

    LaneEntry* hit = NULL;
    for (int k = 0; k < count; k++)
        if (strcmp(entries[k].name, p->hostname) == 0) { hit = &entries[k]; break; }
    if (!hit)
        for (int k = 0; k < count; k++)
            if (strcmp(entries[k].name, "*") == 0) { hit = &entries[k]; break; }
    if (!hit) {
        lane_refusal(err,
            "fetch failed: https host '%s' is not in MIKRO_HTTPS_MAP "
            "(unmapped https never rides - TLS terminates at the forwarder)",
            p->hostname);
        return -1;
    }

    /* the Host-header law: original hostname, port kept unless 443 */
    if (p->port[0] && strcmp(p->port, "443") != 0)
        snprintf(hostHeader, 312, "%s:%s", p->hostname, p->port);
    else
        snprintf(hostHeader, 312, "%s", p->hostname);
    /* the ride: dial the mapped forwarder over http */
    snprintf(p->scheme, sizeof p->scheme, "http");
    snprintf(p->hostname, sizeof p->hostname, "%s", hit->host);
    snprintf(p->port, sizeof p->port, "%u", (unsigned)hit->port);
    return 1;
}

