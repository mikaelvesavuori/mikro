/*
 * dns — the blocking DNS resolver slice (node:dns promises). See dns.h
 * measured surface is resolveMx only.
 */
#include "dns.h"
#include "host.h"
#include "modules.h"

#include <netdb.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/time.h> /* musl does not leak struct timeval from netdb.h
                        (glibc does) */
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <math.h>
#include <stdarg.h>

#define DNS_QNAME_MAX   255
#define DNS_LABEL_MAX   63
#define DNS_RESP_MAX    4096
#define DNS_TIMEOUT_MS  5000
#define DNS_MAX_SERVERS 2

/* ───────────────────── small helpers ───────────────────── */

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;
}

static MValue dns_error(VM* vm, const char* code, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    MValue e = m_error_value(vm, "Error", buf);
    MObject* o = m_as_obj(e);
    m_object_set(o, m_ptr_value(m_string_new("code", 4)),
                 m_ptr_value(m_string_new(code, (uint32_t)strlen(code))));
    return e;
}

static MValue dns_rejected(VM* vm, const char* code, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    MValue reason = dns_error(vm, code, "%s", buf);
    MPromise* p = m_promise_new();
    m_promise_settle(vm, p, 2, reason);
    return m_promise_value(p);
}

static MValue dns_resolved(VM* vm, MValue v) {
    MPromise* p = m_promise_new();
    m_promise_settle(vm, p, 1, v);
    return m_promise_value(p);
}

/* ───────────────────── resolv.conf ───────────────────── */

/* Up to DNS_MAX_SERVERS IPv4 resolver addresses from /etc/resolv.conf.
 * Falls back to 127.0.0.1 (fail-safe: no unexpected egress) when the
 * file is unreadable or names no IPv4 server. */
/* Testing hook: when MIKRO_DNS_SERVER is set ("a.b.c.d[:port]"), it is
 * used instead of /etc/resolv.conf — one server, default port 53. The
 * gate suite uses it to point the resolver at a loopback stub
 * (deterministic answers; no host resolver involved). Not a privacy/
 * policy knob: it only changes where the blocking MX lookup sends its
 * query. */
static uint16_t sDnsPort = 53;
static int resolv_override(const char* out[DNS_MAX_SERVERS], char buf[DNS_MAX_SERVERS][16]) {
    const char* s = getenv("MIKRO_DNS_SERVER");
    if (!s || !*s) return 0;
    char toy[80];
    size_t n = strlen(s);
    if (n >= sizeof toy) return 0;
    memcpy(toy, s, n + 1);
    char* colon = strchr(toy, ':');
    long port = 53;
    if (colon) {
        *colon = '\0';
        char* end = NULL;
        long p = strtol(colon + 1, &end, 10);
        if (!end || *end != '\0' || p < 1 || p > 65535) return 0;
        port = p;
    }
    struct in_addr probe;
    if (inet_pton(AF_INET, toy, &probe) != 1) return 0;
    memcpy(buf[0], toy, strlen(toy) + 1);
    out[0] = buf[0];
    sDnsPort = (uint16_t)port;
    return 1;
}
static int resolv_ipv4(const char* out[DNS_MAX_SERVERS], char buf[DNS_MAX_SERVERS][16]) {
    int n = 0;
    if (resolv_override(out, buf)) return 1;
    sDnsPort = 53;
    FILE* f = fopen("/etc/resolv.conf", "r");
    if (f) {
        char line[512];
        while (n < DNS_MAX_SERVERS && fgets(line, sizeof line, f)) {
            char* p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '#' || *p == ';') continue;
            if (strncmp(p, "nameserver", 10) != 0) continue;
            p += 10;
            while (*p == ' ' || *p == '\t') p++;
            char tok[64];
            size_t ti = 0;
            while (*p && *p != ' ' && *p != '\t' && *p != '\n' && ti < sizeof tok - 1)
                tok[ti++] = *p++;
            tok[ti] = '\0';
            struct in_addr probe;
            if (ti > 0 && inet_pton(AF_INET, tok, &probe) == 1) {
                memcpy(buf[n], tok, ti + 1);
                out[n] = buf[n];
                n++;
            }
        }
        fclose(f);
    }
    if (n == 0) {
        memcpy(buf[0], "127.0.0.1", 10);
        out[0] = buf[0];
        n = 1;
    }
    return n;
}

/* ───────────────────── query build ───────────────────── */

/* Build the MX (type 15) question for `hostname`. Returns the query
 * length in buf, or -1 for an invalid name (empty label, overlong
 * label/name). */
static int build_query(const char* hostname, uint8_t* buf, size_t bufLen, uint16_t qid) {
    if (!hostname || !*hostname) return -1;
    /* strip one trailing dot (fqdn form) */
    size_t hostLen = strlen(hostname);
    if (hostname[hostLen - 1] == '.') hostLen--;
    if (hostLen == 0 || hostLen > DNS_QNAME_MAX) return -1;

    if (bufLen < 512) return -1;
    memset(buf, 0, bufLen);
    buf[0] = (uint8_t)(qid >> 8);
    buf[1] = (uint8_t)(qid & 0xff);
    buf[2] = 0x01; /* rd */
    buf[3] = 0x00;
    buf[4] = 0x00; buf[5] = 0x01; /* qdcount */

    size_t off = 12;
    size_t pos = 0;
    while (pos < hostLen) {
        size_t labEnd = pos;
        while (labEnd < hostLen && hostname[labEnd] != '.') labEnd++;
        size_t labLen = labEnd - pos;
        if (labLen == 0 || labLen > DNS_LABEL_MAX) return -1;
        if (off + 1 + labLen + 5 > bufLen) return -1;
        buf[off++] = (uint8_t)labLen;
        memcpy(buf + off, hostname + pos, labLen);
        off += labLen;
        pos = labEnd;
        if (pos < hostLen) pos++; /* skip '.' */
    }
    buf[off++] = 0x00;
    buf[off++] = 0x00; buf[off++] = 0x0f; /* QTYPE MX */
    buf[off++] = 0x00; buf[off++] = 0x01; /* QCLASS in */
    return (int)off;
}

/* ───────────────────── response parse ───────────────────── */

static uint16_t be16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }

/* Write the dotted name at `off` into out (no trailing dot). Reads
 * through compression pointers; jump budget 64, name ≤ 255 bytes.
 * Returns the number of bytes the caller must skip from `off` (i.e.
 * position after the first pointer, or after the terminating 0), or
 * -1 when malformed. `limit` bounds reads: the name may not read past
 * `limit` except via pointers, which are bounds-checked against
 * `respLen`. */
static int read_name(const uint8_t* resp, size_t respLen, size_t off, size_t limit,
                     char* out, size_t outLen) {
    size_t outLenUsed = 0;
    int jumps = 0;
    size_t cur = off;
    size_t consumed = 0; /* bytes spanned at the original position */
    int jumped = 0;
    if (outLen == 0) return -1;
    out[0] = '\0';
    for (;;) {
        if (cur >= respLen) return -1;
        uint8_t len = resp[cur];
        if ((len & 0xc0) == 0xc0) {
            if (cur + 1 >= respLen) return -1;
            size_t target = ((size_t)(len & 0x3f) << 8) | resp[cur + 1];
            if (target >= respLen) return -1;
            if (!jumped) consumed = (cur + 2) - off;
            jumped = 1;
            if (++jumps > 64) return -1;
            cur = target;
            continue;
        }
        if ((len & 0xc0) != 0) return -1; /* 0x40/0x80 reserved forms */
        if (cur + 1 + len > respLen) return -1;
        if (!jumped) {
            if (limit && cur + 1 + len > limit) return -1;
        }
        cur += 1;
        if (len == 0) break;
        if (outLenUsed + len + 1 > outLen) return -1;
        if (outLenUsed) out[outLenUsed++] = '.';
        memcpy(out + outLenUsed, resp + cur, len);
        outLenUsed += len;
        out[outLenUsed] = '\0';
        cur += len;
    }
    if (!jumped) consumed = cur - off;
    return (int)consumed;
}

typedef struct {
    char exchange[DNS_QNAME_MAX + 1];
    uint16_t priority;
} DnsMx;

#define DNS_MAX_MX 64

typedef struct {
    DnsMx records[DNS_MAX_MX];
    size_t count;
    int truncated;
} DnsParseResult;

static int parse_response(const uint8_t* resp, size_t n, uint16_t qid,
                          const char* hostname, DnsParseResult* out) {
    memset(out, 0, sizeof *out);
    if (n < 12) return -1;
    if (be16(resp) != qid) return -1;               /* not our answer */
    uint16_t flags = be16(resp + 2);
    if (!(flags & 0x8000)) return -1;               /* not a response */
    int rcode = flags & 0x000f;
    if (rcode == 3) return 3;                        /* NXDOMAIN */
    if (rcode == 2) return 2;                        /* SERVFAIL */
    if (rcode == 5) return 5;                        /* REFUSED */
    if (rcode != 0) return 2;                        /* anything else */
    out->truncated = (flags & 0x0200) != 0;

    uint16_t qd = be16(resp + 4);
    uint16_t an = be16(resp + 6);
    if (qd != 1) return -1; /* exactly the one question we asked */
    size_t off = 12;

    /* the question must be our question: same qname (case-insensitive,
     * trailing dot ignored), MX, IN — anything else is not our answer */
    {
        char scratch[DNS_QNAME_MAX + 1];
        int c = read_name(resp, n, off, 0, scratch, sizeof scratch);
        if (c < 0) return -1;
        off += (size_t)c;
        if (off + 4 > n) return -1;
        uint16_t qtype = be16(resp + off);
        uint16_t qclass = be16(resp + off + 2);
        off += 4; /* QTYPE + QCLASS */
        if (qtype != 15 || qclass != 1) return -1; /* MX, IN */
        /* case-insensitive compare, trailing dot ignored */
        size_t hl = strlen(hostname);
        if (hl > 0 && hostname[hl - 1] == '.') hl--;
        size_t sl = strlen(scratch);
        if (sl != hl) return -1;
        for (size_t k = 0; k < sl; k++) {
            char a = scratch[k], b = hostname[k];
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) return -1;
        }
    }

    for (uint16_t i = 0; i < an; i++) {
        char owner[DNS_QNAME_MAX + 1];
        int c = read_name(resp, n, off, 0, owner, sizeof owner);
        if (c < 0) return -1;
        off += (size_t)c;
        if (off + 10 > n) return -1;
        uint16_t type = be16(resp + off);
        uint16_t class_ = be16(resp + off + 2);
        uint16_t rdlen = be16(resp + off + 8);
        off += 10;
        if (off + rdlen > n) return -1;
        if (type == 15 /* MX */ && class_ == 1 /* in */) {
            if (rdlen >= 3 && out->count < DNS_MAX_MX) {
                DnsMx* r = &out->records[out->count];
                r->priority = be16(resp + off);
                int ec = read_name(resp, n, off + 2, off + rdlen, r->exchange,
                                   sizeof r->exchange);
                if (ec < 0) return -1;
                out->count++;
            }
        }
        off += rdlen;
    }
    return 0;
}

/* unpredictable 16-bit qid: /dev/urandom when available; otherwise
 * time/pid mixing (the source-address check in query_mx is the real
 * anti-spoofing control — qid is the belt-and-suspenders) */
static uint16_t dns_qid(void) {
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        uint8_t b[2] = {0, 0};
        ssize_t n = read(fd, b, 2);
        close(fd);
        if (n == 2) return (uint16_t)((b[0] << 8) | b[1]);
    }
    return (uint16_t)(mono_ms() ^ ((uint64_t)getpid() << 8) ^ 0x9e37);
}

/* ───────────────────── the query ───────────────────── */

/* Returns 0 on a parsed response (in *out), or one of the rcode notes
 * (3/2/5 per parse_response, or -1 malformed, or DNS_ERR_IO timeout) via
 * the function's int return. */
#define DNS_ERR_IO (-100)

static int query_mx(const char* hostname, DnsParseResult* out) {
    const char* servers[DNS_MAX_SERVERS];
    char serverBuf[DNS_MAX_SERVERS][16];
    int nsv = resolv_ipv4(servers, serverBuf);

    uint8_t query[512];
    uint16_t qid = dns_qid();
    int qlen = build_query(hostname, query, sizeof query, qid);
    if (qlen < 0) return -1;

    for (int i = 0; i < nsv; i++) {
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) continue;
        struct timeval tv;
        tv.tv_sec = DNS_TIMEOUT_MS / 1000;
        tv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

        struct sockaddr_in dst;
        memset(&dst, 0, sizeof dst);
        dst.sin_family = AF_INET;
        dst.sin_port = htons(sDnsPort);
        if (inet_pton(AF_INET, servers[i], &dst.sin_addr) != 1) {
            close(fd);
            continue;
        }
        ssize_t sent = sendto(fd, query, (size_t)qlen, 0,
                              (struct sockaddr*)&dst, sizeof dst);
        if (sent != qlen) {
            close(fd);
            continue; /* try the next server on I/O failure */
        }
        uint8_t resp[DNS_RESP_MAX];
        /* only the resolver we asked may answer: the source address and
         * port must match the query's destination — off-path forgery
         * is discarded here (a bounded wait, then give up) */
        ssize_t n = -1;
        int strangers = 0;
        for (;;) {
            struct sockaddr_in src;
            socklen_t slen = sizeof src;
            memset(&src, 0, sizeof src);
            n = recvfrom(fd, resp, sizeof resp, 0,
                         (struct sockaddr*)&src, &slen);
            if (n < 0) break; /* timeout or net error */
            if (slen == sizeof src && src.sin_family == AF_INET &&
                src.sin_port == dst.sin_port &&
                src.sin_addr.s_addr == dst.sin_addr.s_addr)
                break; /* our resolver, our answer */
            if (++strangers >= 16) { n = -1; errno = ECONNREFUSED; break; }
            /* a stranger's datagram — discard, keep waiting */
        }
        close(fd);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return DNS_ERR_IO;
            continue; /* network error or endless strangers — next server */
        }
        int pr = parse_response(resp, (size_t)n, qid, hostname, out);
        if (pr == -1 && i + 1 < nsv) continue; /* malformed — try next */
        return pr;
    }
    return DNS_ERR_IO;
}

/* ───────────────────── the native ───────────────────── */

static MValue native_resolve_mx(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 1 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "resolveMx requires a hostname string");
    MString* hs = (MString*)m_as_ptr(args[0]);
    char host[DNS_QNAME_MAX + 1];
    size_t n = hs->len < sizeof host - 1 ? hs->len : sizeof host - 1;
    /* ASCII-only: high units (IDN is out of the profile) and control
     * bytes are a loud refusal — never a silently mangled query */
    for (uint32_t i = 0; i < n; i++) {
        uint16_t u = hs->units[i];
        if (u > 0x7F || u < 0x21)
            m_throw_named(vm, "TypeError",
                          "resolveMx requires an ASCII hostname without control bytes");
        host[i] = (char)u;
    }
    host[n] = '\0';

    DnsParseResult parsed;
    int rc = query_mx(host, &parsed);
    if (rc == DNS_ERR_IO)
        return dns_rejected(vm, "ETIMEOUT", "resolveMx %s failed: timed out or no resolver answered", host);
    if (rc == -1)
        return dns_rejected(vm, "ESERVFAIL", "resolveMx %s failed: malformed DNS response", host);
    if (rc == 3)
        return dns_rejected(vm, "ENOTFOUND", "resolveMx %s failed: NXDOMAIN", host);
    if (rc == 2)
        return dns_rejected(vm, "ESERVFAIL", "resolveMx %s failed: server failure", host);
    if (rc == 5)
        return dns_rejected(vm, "EREFUSED", "resolveMx %s failed: query refused", host); /* node/c-ares code, byte-true */
    if (parsed.truncated)
        return dns_rejected(vm, "ETRUNC", "resolveMx %s failed: response truncated (TCP fallback not in the Mikro profile)", host);
    if (parsed.count == 0)
        return dns_rejected(vm, "ENODATA", "resolveMx %s failed: no MX records", host);

    MArray* arr = m_array_new();
    for (size_t i = 0; i < parsed.count; i++) {
        MObject* rec = m_object_new();
        m_object_set(rec, m_ptr_value(m_string_new("exchange", 8)),
                     m_ptr_value(m_string_new(parsed.records[i].exchange,
                                              (uint32_t)strlen(parsed.records[i].exchange))));
        m_object_set(rec, m_ptr_value(m_string_new("priority", 8)),
                     m_number_value((double)parsed.records[i].priority));
        m_array_set(arr, (uint32_t)i, m_obj_value(rec));
    }
    return dns_resolved(vm, m_arr_value(arr));
}

static const MNativeEntry kDnsPromisesNatives[] = {
    {"resolveMx", native_resolve_mx},
};
const MNativeEntry* m_dns_promises_natives(uint32_t* count) {
    *count = sizeof kDnsPromisesNatives / sizeof kDnsPromisesNatives[0];
    return kDnsPromisesNatives;
}
