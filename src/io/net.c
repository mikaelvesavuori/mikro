/*
 * network tier — the TCP engine + node:net + node:http (+ https/http2
 * registry stubs). Binding design notes:
 *
 * - HTTP/1.1 and HTTP/1.0 only. No pipelining (a second request's bytes
 * are processed but requests are handled in rbuf order), no chunked
 * request bodies (501), no TLS/h2 (the stub modules throw
 * ERR_MIKRO_UNSUPPORTED). Responses are fully buffered; node's wire
 * rule decides the framing: a lone end(body) keeps
 * an exact Content-Length, any write before end() carries Transfer-
 * Encoding: chunked with one frame per chunk — the flush-between-
 * writes streaming tier is not implemented.
 * - listen() takes numeric IPv4/IPv6 hosts ("localhost" → 127.0.0.1,
 * "::1" works); no DNS in the bind path.
 * - listen()'s callback fires synchronously; close()'s callback fires
 * once no tracked connections remain. Idle connections are destroyed
 * immediately on close(); in-flight ones are destroyed once their
 * response finishes flushing.
 * - The request handler runs synchronously; `this` is undefined
 * (mikroserve binds); errors propagate as uncaught exceptions.
 * - fd limits: 64 listeners, 1024 connections by default (MIKRO_MAX_CONN
 *   overrides it, decimal, 1-8192); per-connection input bounded at 4 MiB
 *   (413), headers at 16 KiB (400/431). A connection accepted with no free
 *   slot is answered with 503 + Retry-After before close, never silently
 *   dropped.
 */
#include "net.h"
#include "conn.h"
#include "events.h"
#include "eventsource.h"
#include "ws.h"
#include "sha1.h"
#include "fetch.h" /* the demux hands unknown-fd events to
                     * the client/SSE tiers and fetch's streaming bodies */
#include "stdin.h"
#include "loop.h"
#include "modules.h"
#include "host.h"
#include "object.h"
#include "gc.h"
#include "value.h"
#include "vm.h"

#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <math.h>
#include <string.h>
#include <stdio.h>

#define NET_MAX_LISTEN 64
/* Default connection-table size. MIKRO_MAX_CONN overrides it with a decimal
 * count in [1, 8192]; anything else is a loud refusal at first use. The
 * table is a static array of pointers sized to the hard limit — pages are
 * only touched once a slot is used, so the ceiling costs nothing at rest.
 * Per-connection cost is ~10 KiB (rbuf + MConn + JS face). */
#define NET_MAX_CONN_DEFAULT 1024
#define NET_MAX_CONN_LIMIT 8192
static int sMaxConn = NET_MAX_CONN_DEFAULT;
static int net_max_conn(void) {
    static int cached = 0;
    if (cached) return cached;
    const char* raw = getenv("MIKRO_MAX_CONN");
    if (!raw || !*raw) {
        cached = NET_MAX_CONN_DEFAULT;
        return cached;
    }
    long v = 0;
    for (const char* p = raw; *p; p++) {
        if (*p < '0' || *p > '9') goto invalid;
        v = v * 10 + (long)(*p - '0');
        if (v > NET_MAX_CONN_LIMIT) goto invalid;
    }
    if (v < 1) goto invalid;
    cached = (int)v;
    return cached;
invalid:
    fprintf(stderr,
            "mikro: MIKRO_MAX_CONN must be a decimal connection count "
            "between 1 and %d, got '%s'\n",
            NET_MAX_CONN_LIMIT, raw);
    _exit(2);
}
/* Default request body cap: 4 MB (413). MIKRO_MAX_REQUEST_BYTES
 * overrides it with a decimal byte count in [1024, 1073741824];
 * anything else is a loud refusal at first use. The value is read
 * once and cached. */
static size_t conn_input_max(void) {
    static size_t cached = 0;
    if (cached) return cached;
    const char* raw = getenv("MIKRO_MAX_REQUEST_BYTES");
    if (!raw || !*raw) {
        cached = 4u * 1024u * 1024u;
        return cached;
    }
    size_t v = 0;
    for (const char* p = raw; *p; p++) {
        if (*p < '0' || *p > '9') goto invalid;
        v = v * 10 + (size_t)(*p - '0');
        if (v > 1073741824u) goto invalid;
    }
    if (v < 1024) goto invalid;
    cached = v;
    return cached;
invalid:
    fprintf(stderr,
            "mikro: MIKRO_MAX_REQUEST_BYTES must be decimal bytes "
            "between 1024 and 1073741824, got '%s'\n",
            raw);
    _exit(2);
}
#define HEADER_MAX (16u * 1024u) /* headers block cap */
#define CHUNK 16384

void m_net_check_config(void) {
    (void)conn_input_max(); /* exits loudly on invalid env */
    sMaxConn = net_max_conn(); /* exits loudly on invalid env */
}

static int ws_upgrade_maybe(VM* vm, MConn* c);

/* ───────────────────── internal connection table ───────────────────── */


static MConn* sConns[NET_MAX_CONN_LIMIT];
/* destroyed MConn structs, recycled. The networking tier is
 * static-slot by design; callers deep in the io chain (ws close path,
 * flush tail, error arms) may still hold a pointer across the
 * teardown — the pool makes that safe by construction and stops the
 * reconnection churn from leaking one whole MConn per connection */
#define NET_SPARES_MAX 256
static MConn* sSpares[NET_SPARES_MAX];
static int sSparesN = 0;
static MConn* conn_alloc(void) {
    if (sSparesN > 0) {
        MConn* c = sSpares[--sSparesN];
        memset(c, 0, sizeof *c);
        return c;
    }
    MConn* c = calloc(1, sizeof *c);
    if (!c) m_fatal("out of memory");
    return c;
}
/* Dispatch-lifetime ghosts: the response object for a dispatch in
 * flight, rooted for exactly the dispatch's window. The conn-level
 * resAnchor/liveRes anchors are dropped by conn_destroy when res.end()
 * tears the conn down synchronously inside the handler (connection:
 * close), so a GC in the post-handler jobs drain would otherwise
 * collect the dispatch's response before the tail reads it (SIGSEGV
 * under load). The dispatch owns these slots: set at dispatch start,
 * cleared at dispatch end; conn_destroy never touches them. */
static MValue sDispatchGhosts[NET_MAX_CONN_LIMIT];
static int sListenerFds[NET_MAX_LISTEN];
static uint8_t sListenerHttp[NET_MAX_LISTEN];
static MValue sListenerServer[NET_MAX_LISTEN];
static int sListenerCount;

static MObject* sSrvProto;
static MObject* sReqProto;
static MObject* sResProto;
static MObject* sSockProto;
static int net_inited;

/* — the live tier runs at dispatch return (this file's early
 * section) and reuses the response machinery defined later — the
 * forward declarations: — */
static int res_flag(MObject* res, const char* key);
static void res_set_flag(MObject* res, const char* key, int on);
static void live_frame_bytes(VM* vm, MConn* c, MValue chunk);
static MConn* live_conn_of(VM* vm, MObject* res);
static const char* reason_phrase(int code);
static size_t units_utf8_len(const MString* s);
static size_t put_units_utf8(uint8_t* d, const MString* s);


/* the 16-bit tier's wire boundary for net.c: a bounded UTF-8 view of a
 * string (headers are ASCII by contract; UTF-8 values ride through the
 * same bytes). Prefers the caller's stack buffer;
 * *heap flags the free. */
static char* net_view(const MString* s, char* stackBuf, size_t cap, int* heap) {
    uint32_t n = 0;
    char* v = m_string_utf8((MString*)s, &n);
    *heap = 0;
    if (n < cap) {
        memcpy(stackBuf, v, n);
        stackBuf[n] = '\0';
        free(v);
        return stackBuf;
    }
    *heap = 1;
    return v;
}

/* Request/response keys are literal strings used up to a dozen times
 * per request. Interning turns each repeated use into a pointer
 * compare — no string allocation, no hash recompute, no decode. Two
 * levels: the literal's address identifies the call site (distinct
 * sites may hold distinct pointers for the same text), and a value
 * comparison on the first sight of a pointer reuses the existing
 * string. The table is a GC root (roots_net); overflow caches nothing
 * for that site, never a wrong key. */
#define NET_KEY_CACHE 128
/* hidden and visible keys encode the same text differently (the hidden
 * one carries the \x01 prefix), so each class interns in its own table;
 * inside a class a text maps to exactly one string */
static MValue sKeyCache[2][NET_KEY_CACHE];
static const char* sKeyLit[2][NET_KEY_CACHE];
static int sKeyCount[2];

static MValue intern_key_raw(const char* s, int hidden) {
    int t = hidden ? 1 : 0;
    for (int i = 0; i < sKeyCount[t]; i++)
        if (sKeyLit[t][i] == s) return sKeyCache[t][i];
    MValue encoded = M_UNDEFINED;
    for (int i = 0; i < sKeyCount[t]; i++) {
        /* same text at a different site: reuse the string */
        if (sKeyLit[t][i][0] == s[0] && strcmp(sKeyLit[t][i], s) == 0) {
            encoded = sKeyCache[t][i];
            goto store;
        }
    }
    if (hidden) {
        char buf[64];
        size_t n = strlen(s);
        if (n > sizeof buf - 2) n = sizeof buf - 2;
        buf[0] = '\x01';
        memcpy(buf + 1, s, n);
        encoded = m_ptr_value(m_string_new(buf, (uint32_t)(n + 1)));
    } else {
        encoded = m_ptr_value(m_string_ascii(s));
    }
store:
    if (sKeyCount[t] < NET_KEY_CACHE) {
        sKeyLit[t][sKeyCount[t]] = s;
        sKeyCache[t][sKeyCount[t]] = encoded;
        sKeyCount[t]++;
    }
    return encoded;
}

static MValue hidden_key(const char* s) { return intern_key_raw(s, 1); }
/* a visible (user-facing) key: req.method, res.statusCode, ... */
static MValue intern_key(const char* s) { return intern_key_raw(s, 0); }

static MConn** conn_find(int fd) {
    for (int i = 0; i < sMaxConn; i++)
        if (sConns[i] && sConns[i]->active && !sConns[i]->stale && sConns[i]->fd == fd)
            return &sConns[i];
    return NULL;
}

static MConn* conn_create(VM* vm, int fd, int http, MValue serverV, int li);

static int slot_free(void) {
    for (int i = 0; i < sMaxConn; i++)
        if (!sConns[i] || !sConns[i]->active) return i;
    return -1;
}

/* server hidden bookkeeping */
static double server_conn_delta(MObject* srv, int delta) {
    MValue v = m_object_get(srv, hidden_key("conns"));
    double n = m_is_number(v) ? m_as_double(v) + (double)delta : (double)delta;
    m_object_set(srv, hidden_key("conns"), m_number_value(n));
    return n;
}

/* fire the server's pending close callback once conns reach zero */
static void maybe_finish_close(VM* vm, MValue serverV) {
    if (!m_is_obj(serverV)) return;
    MObject* srv = m_as_obj(serverV);
    MValue closing = m_object_get(srv, hidden_key("closing"));
    if (!m_is_number(closing) || m_as_double(closing) != 1.0) return;
    MValue v = m_object_get(srv, hidden_key("conns"));
    if (m_is_number(v) && m_as_double(v) > 0.0) return;
    MValue cb = m_object_get(srv, hidden_key("closecb"));
    if (!m_is_fn(cb)) return;
    m_object_set(srv, hidden_key("closecb"), M_UNDEFINED);
    int threw = 0;
    MValue ret = m_call_absorbing(vm, cb, M_UNDEFINED, &threw);
    if (!threw) m_jobs_drain(vm); /* microtask boundary, as every loop cb */
    if (threw) m_throw(vm, ret);
}

static void conn_destroy(VM* vm, MConn* c) {
    if (!c->active) return;
    if (c->upgraded) m_ws_conn_release(vm, c);
    /* unlink from the registry BEFORE the struct is freed — no
     * iterator, GC root scan or stale JS face can ever dereference
     * a freed MConn (they all null-check their slots) */
    for (int i = 0; i < sMaxConn; i++) if (sConns[i] == c) sConns[i] = NULL;
    loop_del(c->fd);
    close(c->fd);
    c->active = 0;
    c->stale = 1;
    free(c->rbuf); c->rbuf = NULL;
    free(c->wbuf); c->wbuf = NULL; c->wlen = c->woff = c->wcap = 0;
    c->liveRes = M_UNDEFINED;
    c->resAnchor = M_UNDEFINED;
    if (m_is_obj(c->server)) server_conn_delta(m_as_obj(c->server), -1);
    maybe_finish_close(vm, c->server);
    if (sSparesN < NET_SPARES_MAX) sSpares[sSparesN++] = c;
    else free(c); /* pool full: the struct goes back to the allocator */
}

/* ───────────────────── byte queue / flush ───────────────────── */

/* the client socket tier — defined below the conn
 * machinery it reuses; prototypes for the flush error arm */
static void sock_emit_close(VM* vm, MConn* c, int hadError);
static void sock_emit_error(VM* vm, MConn* c, int e);

/* Reserve n bytes at the tail of the pending-output buffer and return
 * the write position. The response serializer fills the socket buffer
 * directly (no intermediate malloc + second copy), and the buffer's
 * capacity survives a drained flush — one allocation per connection,
 * not one per response. */
static uint8_t* conn_reserve(MConn* c, size_t n) {
    size_t off = c->wlen - c->woff;
    if (c->woff) { /* compact consumed bytes to the front */
        if (off) memmove(c->wbuf, c->wbuf + c->woff, off);
        c->wlen = off;
        c->woff = 0;
    }
    if (c->wlen + n > c->wcap) {
        size_t ncap = c->wcap ? c->wcap : 512;
        while (ncap < c->wlen + n) ncap *= 2;
        uint8_t* grown = realloc(c->wbuf, ncap);
        if (!grown) m_fatal("out of memory");
        c->wbuf = grown;
        c->wcap = ncap;
    }
    uint8_t* p = c->wbuf + c->wlen;
    c->wlen += n;
    return p;
}

void m_ws_write_raw(MConn* c, const uint8_t* bytes, size_t n) {
    memcpy(conn_reserve(c, n), bytes, n);
}

static void conn_queue(MConn* c, const uint8_t* bytes, size_t n) {
    m_ws_write_raw(c, bytes, n);
}
#define conn_flush(vm, c) conn_flush_impl(vm, c)
static void conn_flush_impl(VM* vm, MConn* c);

/* the WS tier's hooks — the http machinery keeps ownership */
void m_ws_flush(struct VM* vm, MConn* c) { conn_flush_impl((VM*)vm, c); }
void m_ws_teardown(struct VM* vm, MConn* c) { conn_destroy((VM*)vm, c); }
uint32_t m_ws_slot_index(MConn* c) {
    for (uint32_t i = 0; i < (uint32_t)sMaxConn; i++)
        if (sConns[i] == c) return i + 1;
    return 0;
}

static void conn_flush_impl(VM* vm, MConn* c) {
    for (;;) {
        size_t pending = c->wlen - c->woff;
        if (pending == 0) break;
        ssize_t n = write(c->fd, c->wbuf + c->woff, pending);
        if (n > 0) { c->woff += (size_t)n; continue; }
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
        if (c->client) {
            sock_emit_error(vm, c, errno == EPIPE ? EPIPE : errno);
            sock_emit_close(vm, c, 1);
        }
        conn_destroy(vm, c);
        return;
    }
    if (c->wlen - c->woff == 0) {
        c->wlen = c->woff = 0; /* keep the capacity (conn_destroy frees) */
        if (c->wantWrite) {
            loop_mod(c->fd, MIKRO_POLL_READ);
            c->wantWrite = 0;
        }
        if (c->closeAfterFlush) {
            conn_destroy(vm, c);
            return;
        }
        if (c->client && c->endQueued) {
            /* our fin goes out; reads continue until the peer's fin —
             * the node half-close law. When the peer FINed earlier
             * (allowHalfOpen held us open), both sides are done the
             * moment ours lands: complete the close here. */
            if (!c->shutdownSent) {
                c->shutdownSent = 1;
                shutdown(c->fd, SHUT_WR);
            }
            c->endQueued = 0;
            if (c->readEnded) {
                sock_emit_close(vm, c, c->hadErr);
                conn_destroy(vm, c);
                return;
            }
        }
        if (c->client && c->writeCbCount > 0) {
            /* the write-callback FIFO fires in order when the queue
             * drains (node's write(payload, cb) law) */
            MValue fired[8];
            int nf = c->writeCbCount;
            memcpy(fired, c->writeCbs, (size_t)nf * sizeof(MValue));
            c->writeCbCount = 0;
            for (int k = 0; k < nf; k++) {
                if (!m_is_fn(fired[k])) continue;
                int threw = 0;
                MValue ret = m_call_absorbing(vm, fired[k], M_UNDEFINED, &threw);
                if (threw) m_throw(vm, ret);
            }
        }
        maybe_finish_close(vm, c->server);
    } else if (!c->wantWrite) {
        loop_mod(c->fd, MIKRO_POLL_READ | MIKRO_POLL_WRITE);
        c->wantWrite = 1;
    }
}

static void conn_queue_error(VM* vm, MConn* c, int code, const char* text) {
    char buf[256];
    int n = snprintf(buf, sizeof buf,
                     "HTTP/1.1 %d Error\r\nContent-Type: text/plain\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                     code, strlen(text), text);
    conn_queue(c, (uint8_t*)buf, (size_t)n);
    c->closeAfterFlush = 1;
    conn_flush(vm, c);
}

/* ───────────────────── HTTP/1.x head parsing ───────────────────── */

static int find_crlf(const uint8_t* p, size_t n, size_t from) {
    for (size_t i = from; i + 1 < n; i++)
        if (p[i] == '\r' && p[i + 1] == '\n') return (int)i;
    return -1;
}

/* locate "\r\n\r\n" — the end of the header block; 0 = not yet, else
 * the head length (bytes through the blank line) */
static size_t find_header_end(const uint8_t* p, size_t n) {
    if (n < 4) return 0;
    for (size_t i = 0; i + 3 < n; i++)
        if (p[i] == '\r' && p[i + 1] == '\n' && p[i + 2] == '\r' && p[i + 3] == '\n')
            return i + 4;
    return 0;
}

/* parse the request line + headers already in rbuf (through headLen);
 * fills conn fields. Returns 0 on success, -1 on malformed. */
static int conn_parse_head(MConn* c) {
    size_t headEnd = c->headLen;
    const uint8_t* b = c->rbuf;
    int eol = find_crlf(b, headEnd, 0);
    if (eol <= 0 || eol > 8192) return -1;
    /* method SP target SP version */
    const uint8_t* line = b;
    size_t lineLen = (size_t)eol;
    int sp1 = -1, sp2 = -1;
    for (size_t i = 0; i < lineLen; i++) {
        if (line[i] == ' ') {
            if (sp1 < 0) sp1 = (int)i;
            else { sp2 = (int)i; break; }
        }
    }
    if (sp1 <= 0 || sp2 <= sp1 + 1) return -1;
    size_t mlen = (size_t)sp1, tlen = (size_t)sp2 - (size_t)(sp1 + 1), vlen = lineLen - (size_t)sp2 - 1;
    if (mlen >= sizeof c->method || tlen >= sizeof c->target || vlen >= sizeof c->version)
        return -1;
    memcpy(c->method, line, mlen);          c->method[mlen] = 0;
    memcpy(c->target, line + sp1 + 1, tlen); c->target[tlen] = 0;
    memcpy(c->version, line + sp2 + 1, vlen); c->version[vlen] = 0;
    for (size_t i = 0; i < mlen; i++)
        if (c->method[i] >= 'a' && c->method[i] <= 'z') c->method[i] -= 32;
    if (memcmp(c->version, "HTTP/1.1", 8) == 0) c->httpMinor = 1;
    else if (memcmp(c->version, "HTTP/1.0", 8) == 0) c->httpMinor = 0;
    else return -1;
    c->headLen = headEnd;
    /* headers */
    size_t pos = (size_t)eol + 2;
    MArray* kvs = m_array_new();
    int hasTE = 0, clCount = 0;
    c->bodyLen = 0;
    c->connClose = 0;
    c->kaFlag = 0;
    while (pos < headEnd - 2) {           /* last "\r\n" pair ends the block */
        int e = find_crlf(b, headEnd, pos);
        if (e < 0) break;
        size_t ll = (size_t)e - pos;
        if (ll == 0) break;
        const uint8_t* hl = b + pos;
        int colon = -1;
        for (size_t i = 0; i < ll; i++)
            if (hl[i] == ':') { colon = (int)i; break; }
        if (colon > 0) {
            size_t nlen = (size_t)colon;
            size_t vstart = (size_t)colon + 1;
            while (vstart < ll && hl[vstart] == ' ') vstart++;
            size_t vlen2 = ll - vstart;
            while (vlen2 > 0 && hl[vstart + vlen2 - 1] == ' ') vlen2--;
            if (nlen <= 64 && vlen2 <= 8192) {
                char lname[65];
                memcpy(lname, hl, nlen);
                for (size_t i = 0; i < nlen; i++) {
                    char ch = lname[i];
                    if (ch >= 'A' && ch <= 'Z') lname[i] = (char)(ch + 32);
                }
                lname[nlen] = 0;
                MObject* kv = m_object_new();
                m_object_set(kv, hidden_key("n"),
                             m_ptr_value(m_string_new(lname, (uint32_t)nlen)));
                m_object_set(kv, hidden_key("v"),
                             m_ptr_value(m_string_new((const char*)hl + vstart,
                                                      (uint32_t)vlen2)));
                m_array_set(kvs, kvs->len, m_obj_value(kv));
                if (nlen == 14 && memcmp(lname, "content-length", 14) == 0) {
                    clCount++;
                    if (clCount > 1) return -1; /* duplicate CL: 400 (node-true) */
                    double cl = 0.0;
                    for (size_t i = 0; i < vlen2; i++) {
                        if (hl[vstart + i] < '0' || hl[vstart + i] > '9') { cl = -1; break; }
                        cl = cl * 10.0 + (double)(hl[vstart + i] - '0');
                        if (cl > (double)conn_input_max()) return -3;
                    }
                    if (cl < 0) return -1;
                    c->bodyLen = (size_t)cl;
                } else if (nlen == 17 && memcmp(lname, "transfer-encoding", 17) == 0) {
                    hasTE = 1;
                } else if (nlen == 10 && memcmp(lname, "connection", 10) == 0) {
                    /* value case-insensitive contains "close" */
                    char vbuf[64];
                    size_t cp = vlen2 < sizeof vbuf - 1 ? vlen2 : sizeof vbuf - 1;
                    for (size_t i = 0; i < cp; i++) {
                        char ch = (char)hl[vstart + i];
                        if (ch >= 'A' && ch <= 'Z') ch = (char)(ch + 32);
                        vbuf[i] = ch;
                    }
                    vbuf[cp] = 0;
                    if (strstr(vbuf, "close")) c->connClose = 1;
                    if (strstr(vbuf, "keep-alive")) c->kaFlag = 1;
                }
            }
        }
        pos = (size_t)e + 2;
    }
    /* CL+TE is the classic smuggling pair — a front proxy that honors
     * one and a back end that honors the other disagree on where the
     * body ends. mikro refuses chunked outright (TE-only), so the
     * combined head is refused the same way: never a silent fallback
     * to Content-Length */
    if (hasTE) return -2;   /* chunked request bodies unsupported */
    c->headerKvs = m_arr_value(kvs);
    return 0;
}

/* ───────────────────── listeners ───────────────────── */

static int listener_find(int fd) {
    for (int i = 0; i < NET_MAX_LISTEN; i++)
        if (sListenerFds[i] == fd) return i;
    return -1;
}

static void listener_unregister(int fd) {
    int i = listener_find(fd);
    if (i < 0) return;
    for (int j = i + 1; j < NET_MAX_LISTEN; j++) {
        sListenerFds[j - 1] = sListenerFds[j];
        sListenerHttp[j - 1] = sListenerHttp[j];
        sListenerServer[j - 1] = sListenerServer[j];
    }
    sListenerCount--;
}

static void listener_accept(VM* vm, int li) {
    int lfd = sListenerFds[li];
    for (;;) {
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
            if (errno == ECONNABORTED) continue;
            return;
        }
        fcntl(fd, F_SETFL, O_NONBLOCK);
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        conn_create(vm, fd, sListenerHttp[li], sListenerServer[li], li);
    }
}

/* ───────────────────── request dispatch ───────────────────── */

static MValue build_headers_object(MConn* c) {
    MObject* h = m_object_new();
    if (m_is_arr(c->headerKvs)) {
        MArray* kvs = m_as_arr(c->headerKvs);
        for (uint32_t i = 0; i < kvs->len; i++) {
            MValue kv = kvs->items[i];
            if (!m_is_obj(kv)) continue;
            MObject* o = m_as_obj(kv);
            MValue n = m_object_get(o, hidden_key("n"));
            MValue v = m_object_get(o, hidden_key("v"));
            if (!m_is_string(n) || !m_is_string(v)) continue;
            m_object_set(h, n, v);
        }
    }
    return m_obj_value(h);
}

static MValue conn_socket(MConn* c) {
    /* req.socket is one object per connection in node — cached here so a
     * keep-alive stream of requests costs no per-request syscalls or
     * allocations (the address was resolved once at accept time) */
    if (m_is_obj(c->socketV)) return c->socketV;
    MObject* s = m_object_new();
    m_object_set(s, intern_key("remoteAddress"),
                 m_ptr_value(m_string_new(c->remote,
                                          (uint32_t)strlen(c->remote))));
    c->socketV = m_obj_value(s);
    return c->socketV;
}

static MObject* build_req_object(VM* vm, MConn* c) {
    /* the request object both HTTP dispatch and the WS upgrade hand
     * to JS — one shape: method/url/httpVersion/headers/socket, plus
     * the body as hidden "pd" when present (WS handshakes never carry
     * one, so the upgrade path simply never reads it) */
    (void)vm;
    MObject* reqo = m_object_new();
    reqo->proto = sReqProto;
    m_object_set(reqo, intern_key("method"),
                 m_ptr_value(m_string_new(c->method, (uint32_t)strlen(c->method))));
    m_object_set(reqo, intern_key("url"),
                 m_ptr_value(m_string_new(c->target, (uint32_t)strlen(c->target))));
    {
        char hv[4];
        snprintf(hv, sizeof hv, "1.%d", c->httpMinor);
        m_object_set(reqo, intern_key("httpVersion"),
                     m_ptr_value(m_string_new(hv, (uint32_t)strlen(hv))));
    }
    m_object_set(reqo, intern_key("headers"), build_headers_object(c));
    m_object_set(reqo, intern_key("socket"), conn_socket(c));
    /* buffer the whole body on the request; the eager req.on() delivers
     * it to listeners at registration time (sync-settling universe) */
    if (c->bodyLen > 0)
        m_object_set(reqo, hidden_key("pd"),
                     m_buffer_value(m_buffer_new(m_string_latin1(
                                          (const char*)(c->rbuf + c->headLen),
                                          (uint32_t)c->bodyLen))));
    return reqo;
}

static void conn_dispatch(VM* vm, MConn* c) {
    /* status default: mikroserve assigns res.statusCode; absent means 200 */
    MObject* reqo = build_req_object(vm, c);

    MObject* reso = m_object_new();
    reso->proto = sResProto;
    /* hl/bd/wh/en are lazy: every reader treats an absent hidden key as
     * its zero value, and the writers materialize on first use — a bare
     * 200-with-defaults response allocates neither array nor flag */
    m_object_set(reso, intern_key("statusCode"), m_number_value(200));
    /* find the conn's slot index for the res -> conn back-reference */
    uint32_t cidx = 0;
    for (int i = 0; i < sMaxConn; i++)
        if (sConns[i] == c) { cidx = (uint32_t)i + 1; break; }
    m_object_set(reso, hidden_key("c"), m_number_value((double)cidx));

    MValue handler = M_UNDEFINED;
    if (m_is_obj(c->server)) {
        MValue h = m_object_get(m_as_obj(c->server), hidden_key("handler"));
        if (m_is_fn(h)) handler = h;
    }
    /* anchor the response object across the handler + the microtask
     * drain: the raw C local is not a GC root, and the drain may run
     * GC — an unreferenced reso was collected and recycled mid-flight,
     * then read here (SIGSEGV under load). Cleared at the end of the
     * dispatch; the live-mode path re-roots it via liveRes. */
    c->resAnchor = m_obj_value(reso);
    if (cidx >= 1) sDispatchGhosts[cidx - 1] = m_obj_value(reso);
    if (!m_is_fn(handler)) { /* no http handler: 404 + close */
        conn_queue_error(vm, c, 404, "no request handler registered");
        c->resAnchor = M_UNDEFINED;
        if (cidx >= 1) sDispatchGhosts[cidx - 1] = 0;
        return;
    }
    int threw = 0;
    MValue ret = m_call_absorbing2(vm, handler, m_obj_value(reqo), m_obj_value(reso),
                                   &threw);
    if (!threw) m_jobs_drain(vm); /* microtask boundary, as every loop cb */
    if (threw) m_throw(vm, ret);
    /* — the G2 law: wrote-then-returned (no end()) enters
     * live mode. Buffered responses (end() in-handler) never touch
     * this path; their bytes stay exactly as they were. */
    {
        MObject* rl = reso;
        if (!res_flag(rl, "\x01" "en") && res_flag(rl, "\x01wh") &&
            c->active && !c->stale) {
            int userCL = 0, userTE = 0, userConn = 0;
            MValue hv = m_object_get(rl, hidden_key("hl"));
            MArray* hl = m_is_arr(hv) ? m_as_arr(hv) : NULL;
            if (hl)
                for (uint32_t i = 0; i < hl->len; i++) {
                    MValue e = hl->items[i];
                    if (!m_is_obj(e)) continue;
                    MValue en = m_object_get(m_as_obj(e), hidden_key("n"));
                    if (!m_is_string(en)) continue;
                    MString* es = m_as_string(en);
                    char low[32];
                    size_t n2 = es->len < sizeof low - 1 ? es->len : sizeof low - 1;
                    for (size_t j = 0; j < n2; j++) {
                        char ch = (char)es->units[j];
                        low[j] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 32) : ch;
                    }
                    low[n2] = 0;
                    if (strcmp(low, "content-length") == 0) userCL = 1;
                    else if (strcmp(low, "transfer-encoding") == 0) userTE = 1;
                    else if (strcmp(low, "connection") == 0) userConn = 1;
                }
            if (userCL || userTE)
                m_throw_named(vm, "Error",
                              "content-length/transfer-encoding are not "
                              "combinable with a live (write-then-return) "
                              "response - the Mikro profile");
            /* the live head: status + user headers + forced chunked
             * + Connection: close (the no-resume law) */
            MValue sc = m_object_get(rl, intern_key("statusCode"));
            double sd = m_is_number(sc) ? m_as_double(sc) : 200.0;
            if (isnan(sd) || sd < 100 || sd > 999)
                m_throw_named(vm, "RangeError", "Invalid status code: %g", sd);
            int status = (int)sd;
            const char* reason = reason_phrase(status);
            char head[64];
            int hn = snprintf(head, sizeof head, "HTTP/1.1 %d %s\r\n",
                              status, reason);
            conn_queue(c, (const uint8_t*)head, (size_t)hn);
            if (hl)
                for (uint32_t i = 0; i < hl->len; i++) {
                    MValue e = hl->items[i];
                    if (!m_is_obj(e)) continue;
                    MValue en = m_object_get(m_as_obj(e), hidden_key("n"));
                    MValue ev = m_object_get(m_as_obj(e), hidden_key("v"));
                    if (!m_is_string(en) || !m_is_string(ev)) continue;
                    MString* es = m_as_string(en);
                    MString* vs = m_as_string(ev);
                    size_t pl = units_utf8_len(es) + units_utf8_len(vs) + 4;
                    uint8_t* p = conn_reserve(c, pl);
                    size_t o = put_units_utf8(p, es);
                    p[o++] = ':'; p[o++] = ' ';
                    o += put_units_utf8(p + o, vs);
                    p[o++] = '\r'; p[o++] = '\n';
                }
            static const char teHdr[] = "Transfer-Encoding: chunked\r\n";
            conn_queue(c, (const uint8_t*)teHdr, sizeof teHdr - 1);
            static const char cnHdr[] = "Connection: close\r\n";
            /* a user-set Connection wins over the forced no-resume
             * close — printing both would emit the header twice */
            if (!userConn)
                conn_queue(c, (const uint8_t*)cnHdr, sizeof cnHdr - 1);
            conn_queue(c, (const uint8_t*)"\r\n", 2);
            /* the chunks so far each take their frame */
            MValue bdv = m_object_get(rl, hidden_key("bd"));
            MArray* bd = m_is_arr(bdv) ? m_as_arr(bdv) : NULL;
            if (bd)
                for (uint32_t i = 0; i < bd->len; i++)
                    live_frame_bytes(vm, c, bd->items[i]);
            res_set_flag(rl, "\x01lv", 1);
            c->liveRes = m_obj_value(reso);
            conn_flush(vm, c);
        }
    }
    /* NOTE: no post-handler body/'end'/'close' emission here. The eager
     * req.on() path delivers every buffered event at listener-registration
     * time (sync-settling universe — see fetch.h/net.c notes); emitting
     * again here would double-fire them (a payload unguarded listener
     * called native_res_end twice → uncaught exception → the process
     * died with the next connection refused). */
    c->resAnchor = M_UNDEFINED; /* the anchor's job ends with the dispatch */
    if (cidx >= 1) sDispatchGhosts[cidx - 1] = 0; /* the ghost's job too */
}

static void conn_process(VM* vm, MConn* c) {
    for (;;) {
        if (!c->active || c->stale) return;
        if (c->upgraded) { m_ws_inbound(vm, c); return; }   /*   */
        if (c->liveRes != M_UNDEFINED) {
            /* discard law: while a response is live, extra
             * inbound bytes never parse as a request — the request
             * cycle does not resume under a live stream. Bounded by
             * HEADER_MAX cumulatively; past it, the conn tears down */
            c->liveInbound += (int)c->rlen;
            c->rlen = 0;
            c->headLen = 0;
            c->headParsed = 0;
            if (c->liveInbound > (int)HEADER_MAX) conn_destroy(vm, c);
            return;
        }
        if (c->headLen == 0) {
            size_t h = find_header_end(c->rbuf, c->rlen);
            if (h == 0) {
                if (c->rlen > HEADER_MAX)
                    conn_queue_error(vm, c, 431, "request headers too large");
                return;
            }
            /* the head end exists but lives past the cap: the bound is
             * on the head block, not merely on waiting — refuse it the
             * same way (the documented 16 KiB, node's default size) */
            if (h > HEADER_MAX) {
                conn_queue_error(vm, c, 431, "request headers too large");
                return;
            }
            c->headLen = h;
        }
        if (!c->headParsed) {
            int rc = conn_parse_head(c);
            if (rc == -2) { conn_queue_error(vm, c, 501, "chunked request bodies are not supported"); return; }
            if (rc == -3) { conn_queue_error(vm, c, 413, "request body too large"); return; }
            if (rc < 0)   { conn_queue_error(vm, c, 400, "malformed request line or headers"); return; }
            c->headParsed = 1;
            if (ws_upgrade_maybe(vm, c)) return;   /*   */
        }
        size_t total = c->headLen + c->bodyLen;
        if (c->rlen < total) return;   /* wait for more bytes */
        conn_dispatch(vm, c);
        if (!c->active || c->stale) return;
        /* consume this request's bytes (pipelined remainder stays) */
        size_t consumed = c->headLen + c->bodyLen;
        memmove(c->rbuf, c->rbuf + consumed, c->rlen - consumed);
        c->rlen -= consumed;
        c->headLen = 0;
        c->bodyLen = 0;
        c->headParsed = 0;
        c->headerKvs = M_UNDEFINED;
    }
}

/* canned refusal for a full connection table — the peer gets a real HTTP
 * response with Retry-After instead of a bare TCP drop */
static const char BUSY_RESPONSE[] =
    "HTTP/1.1 503 Service Unavailable\r\n"
    "Content-Type: text/plain\r\n"
    "Content-Length: 12\r\n"
    "Connection: close\r\n"
    "Retry-After: 1\r\n"
    "\r\n"
    "server busy\n"; /* body is 12 bytes */
static void conn_write_busy(int fd) {
    ssize_t w = write(fd, BUSY_RESPONSE, sizeof BUSY_RESPONSE - 1);
    (void)w;
}

static MConn* conn_create(VM* vm, int fd, int http, MValue serverV, int li) {
    (void)vm;
    int slot = slot_free();
    if (slot < 0) {
        if (http) conn_write_busy(fd);
        close(fd);
        return NULL;
    }
    MConn* c = conn_alloc();
    c->active = 1;
    c->fd = fd;
    c->socketV = M_UNDEFINED;
    strcpy(c->remote, "0.0.0.0");
    {
        struct sockaddr_storage ss;
        socklen_t sl = sizeof ss;
        if (getpeername(fd, (struct sockaddr*)&ss, &sl) == 0) {
            if (ss.ss_family == AF_INET)
                inet_ntop(AF_INET, &((struct sockaddr_in*)&ss)->sin_addr,
                          c->remote, sizeof c->remote);
            else if (ss.ss_family == AF_INET6)
                inet_ntop(AF_INET6, &((struct sockaddr_in6*)&ss)->sin6_addr,
                          c->remote, sizeof c->remote);
        }
    }
    c->http = http;
    c->server = serverV;
    c->liveRes = M_UNDEFINED;
    c->resAnchor = M_UNDEFINED;
    c->rcap = 8192;
    c->rbuf = malloc(c->rcap);
    c->headerKvs = M_UNDEFINED;
    if (!c->rbuf) m_fatal("out of memory");
    sConns[slot] = c;
    if (m_is_obj(serverV)) {
        server_conn_delta(m_as_obj(serverV), 1);
        if (!http) {
            MValue h = m_object_get(m_as_obj(serverV), hidden_key("handler"));
            if (m_is_fn(h)) {
                MValue sock = conn_socket(c);
                m_ee_emit_n(vm, serverV, "connection", &sock, 1);
            }
        }
    }
    (void)li;
    if (loop_add(fd, MIKRO_POLL_READ) != 0) {
        /* can't track the fd — refuse rather than leak the slot */
        if (http) conn_write_busy(fd);
        conn_destroy(vm, c); /* closes fd, frees everything, unlinks the slot */
        return NULL;
    }
    return c;
}

static void conn_on_read(VM* vm, MConn* c) {
    for (;;) {
        if (c->rlen == c->rcap) {
            if (c->rcap >= conn_input_max()) {
                conn_queue_error(vm, c, 413, "request body too large");
                return;
            }
            size_t ncap = c->rcap * 2;
            if (ncap > conn_input_max()) ncap = conn_input_max();
            uint8_t* grown = realloc(c->rbuf, ncap);
            if (!grown) m_fatal("out of memory");
            c->rbuf = grown;
            c->rcap = ncap;
        }
        ssize_t n = read(c->fd, c->rbuf + c->rlen, c->rcap - c->rlen);
        if (n > 0) {
            c->rlen += (size_t)n;
            conn_process(vm, c);
            if (!c->active || c->stale) return;
            continue;
        }
        if (n == 0) {
            if (c->upgraded) m_ws_peer_eof(vm, c);          /*  1006 */
            else conn_destroy(vm, c);
            return;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
        conn_destroy(vm, c);
        return;
    }
}

/* ───────────────────── : the client socket tier ─────────────────────
 * Live bidirectional io, the parked-list substrate: a connection that
 * stays open while JS handlers are suspended, inbound bytes driving
 * dispatch. The tier reuses the MConn table + conn_queue/conn_flush
 * machinery; the demux routes client conns through the live path.
 * Plain TCP only; the dial law is fetch's law. */

static size_t units_utf8_len(const MString* s);
static size_t put_units_utf8(uint8_t* d, const MString* s);

#define SOCK_HIGH_WATER 16384

static MObject* sock_this(VM* vm, MValue thisv, const char* who) {
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError",
                      "Socket.prototype.%s called on an incompatible receiver", who);
    return m_as_obj(thisv);
}

static MConn* sock_conn_of(VM* vm, MObject* o, const char* who) {
    MValue k = m_object_get(o, hidden_key("k"));
    if (!m_is_number(k))
        m_throw_named(vm, "TypeError",
                      "Socket.prototype.%s called on an incompatible receiver", who);
    double d = m_as_double(k);
    if (d < 0 || d >= (double)sMaxConn)
        m_throw_named(vm, "Error", "Socket is closed");
    MConn* c = sConns[(int)d];
    if (!c || !c->active || !c->client)
        m_throw_named(vm, "Error", "Socket is closed");
    return c;
}

static void sock_emit_close(VM* vm, MConn* c, int hadError) {
    if (c->closeEmitted) return;
    c->closeEmitted = 1;
    if (m_is_obj(c->socketV)) {
        MValue a[1] = {hadError ? M_TRUE : M_FALSE};
        m_ee_emit_n(vm, c->socketV, "close", a, 1);
    }
}

static const char* sock_errno_code(int e) {
    switch (e) {
        case ECONNREFUSED: return "ECONNREFUSED";
        case EHOSTUNREACH: return "EHOSTUNREACH";
        case ENETUNREACH: return "ENETUNREACH";
        case ETIMEDOUT: return "ETIMEDOUT";
        case ECONNRESET: return "ECONNRESET";
        case EPIPE: return "EPIPE";
        default: return "ESOCKET";
    }
}

static void sock_emit_error(VM* vm, MConn* c, int e) {
    char mbuf[128];
    if (strcmp(sock_errno_code(e), "ESOCKET") == 0)
        snprintf(mbuf, sizeof mbuf, "socket error %d", e);
    else if (e == ECONNRESET)
        snprintf(mbuf, sizeof mbuf, "read ECONNRESET");
    else if (e == EPIPE)
        snprintf(mbuf, sizeof mbuf, "write EPIPE");
    else
        snprintf(mbuf, sizeof mbuf, "connect %s %s:%d",
                 sock_errno_code(e), c->remote, c->remotePort);
    MValue ev = m_error_value(vm, "Error", mbuf);
    m_object_set(m_as_obj(ev), intern_key("code"),
                 m_ptr_value(m_string_ascii(sock_errno_code(e))));
    m_object_set(m_as_obj(ev), intern_key("errno"), m_number_value((double)e));
    c->hadErr = 1;
    if (!m_is_obj(c->socketV)) return;
    int handled = m_ee_emit_n_handled(vm, c->socketV, "error", &ev, 1);
    if (!handled) {
        /* node's law: an unhandled 'error' crashes the process — the
         * loop's landing pad gets it (never a mid-callback silent swallow) */
        m_throw(vm, ev);
    }
}

/* the utf8 decoder for setEncoding('utf8') data events: bytes -> units,
 * derived pairs combine, and a truncated trailing sequence is held
 * back (u8rem) for the next chunk — the node string_decoding law.
 * Invalid sequences decode to U+FFFD (the out-of-profile row; gates ride
 * well-formed utf8 only). */
static MString* sock_utf8_decode(const uint8_t* p, size_t n) {
    uint16_t units[CHUNK + 4];
    uint32_t m = 0;
    size_t i = 0;
    while (i < n) {
        uint8_t b0 = p[i];
        if (b0 < 0x80) { units[m++] = b0; i += 1; continue; }
        int need = 0; uint32_t cp = 0;
        if ((b0 & 0xE0) == 0xC0) { need = 1; cp = b0 & 0x1F; }
        else if ((b0 & 0xF0) == 0xE0) { need = 2; cp = b0 & 0x0F; }
        else if ((b0 & 0xF8) == 0xF0) { need = 3; cp = b0 & 0x07; }
        int ok = need > 0 && i + (size_t)need < n + 1 && i + (size_t)need <= n - 1 + 1;
        if (ok && i + (size_t)need <= n) {
            for (int k = 1; k <= need; k++) {
                uint8_t cc = p[i + (size_t)k];
                if ((cc & 0xC0) != 0x80) { ok = 0; break; }
                cp = (cp << 6) | (uint32_t)(cc & 0x3F);
            }
        } else ok = 0;
        if (!ok || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            units[m++] = 0xFFFD; i += 1; continue;
        }
        i += (size_t)need + 1;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            units[m++] = (uint16_t)(0xD800 | (cp >> 10));
            units[m++] = (uint16_t)(0xDC00 | (cp & 0x3FF));
        } else units[m++] = (uint16_t)cp;
    }
    MString* out = gc_alloc(GC_STRING, sizeof(MString) + m * sizeof(uint16_t));
    out->len = m;
    out->hash = 0;
    memcpy(out->units, units, (size_t)m * sizeof(uint16_t));
    return out;
}

static void client_emit_data(VM* vm, MConn* c, const uint8_t* buf, size_t n) {
    MValue payload;
    if (c->encoding) {
        uint8_t all[CHUNK + 4];
        size_t alen = 0;
        if (c->u8remLen) {
            memcpy(all, c->u8rem, (size_t)c->u8remLen);
            alen = (size_t)c->u8remLen;
            c->u8remLen = 0;
        }
        memcpy(all + alen, buf, n);
        alen += n;
        /* hold back an incomplete trailing sequence (max 4 bytes):
         * walk back over continuation bytes, then the lead decides —
         * a multibyte lead whose sequence has not fully arrived holds;
         * a lone lead byte never decodes. A split code point decodes
         * once, wherever the wire split it. */
        size_t hb = 0;
        size_t j = alen;
        while (hb < 3 && j > 0 && (all[j - 1] & 0xC0) == 0x80) { hb++; j--; }
        if (j > 0) {
            unsigned lead = all[j - 1];
            size_t need = (lead & 0xE0) == 0xC0 ? 2
                        : (lead & 0xF0) == 0xE0 ? 3
                        : (lead & 0xF8) == 0xF0 ? 4 : 1;
            size_t avail = alen - (j - 1);
            if (need > 1 && avail < need) hb = avail;
            else hb = 0;
        } else {
            hb = 0; /* stray continuation bytes: decode to U+FFFD */
        }
        size_t dlen = alen - hb;
        if (hb > 0) { memcpy(c->u8rem, all + dlen, hb); c->u8remLen = (int)hb; }
        payload = m_ptr_value(sock_utf8_decode(all, dlen));
    } else {
        /* the fetch body law: bytes minted as unit-per-byte units into a
         * Buffer — same shape every Buffer face uses */
        MString* u = gc_alloc(GC_STRING, sizeof(MString) + n * sizeof(uint16_t));
        u->len = (uint32_t)n;
        u->hash = 0;
        for (size_t k = 0; k < n; k++) u->units[k] = (uint16_t)buf[k];
        payload = m_buffer_value(m_buffer_new(u));
    }
    if (m_is_obj(c->socketV))
        m_ee_emit_n(vm, c->socketV, "data", &payload, 1);
}

static void client_eof(VM* vm, MConn* c) {
    c->readEnded = 1;
    if (c->endEmitted) {
        /* repeated EOF after our fin: full close */
        if (c->shutdownSent) {
            sock_emit_close(vm, c, c->hadErr);
            conn_destroy(vm, c);
        }
        return;
    }
    c->endEmitted = 1;
    if (m_is_obj(c->socketV))
        m_ee_emit_n(vm, c->socketV, "end", NULL, 0);
    if (c->shutdownSent) {
        sock_emit_close(vm, c, c->hadErr);
        conn_destroy(vm, c);
        return;
    }
    if (!c->allowHalfOpen) {
        /* node's default law (allowHalfOpen=false): the peer's fin
         * auto-ends our writable side — the socket closes when both
         * FINs are out (ours already implied by EOF timing) */
        c->shutdownSent = 1;
        shutdown(c->fd, SHUT_WR);
        sock_emit_close(vm, c, c->hadErr);
        conn_destroy(vm, c);
        return;
    }
    /* allowHalfOpen=true: still writable. Stop reading (EOF would
     * busy-loop the readiness poll) — a later write() re-registers
     * the fd, and our fin re-arms the close path. */
    if (!c->wantWrite) loop_del(c->fd);
}

static void client_on_read(VM* vm, MConn* c) {
    for (;;) {
        uint8_t buf[CHUNK];
        ssize_t n = read(c->fd, buf, sizeof buf);
        if (n > 0) {
            client_emit_data(vm, c, buf, (size_t)n);
            if (!c->active || c->stale) return;
            continue;
        }
        if (n == 0) { client_eof(vm, c); return; }
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
        sock_emit_error(vm, c, errno);
        sock_emit_close(vm, c, 1);
        conn_destroy(vm, c);
        return;
    }
}

/* the dial law : numeric IPv4 or localhost, port 1..65535 —
 * fetch's law, names belong to the edge tier */
static void sock_dial_check(VM* vm, const char* host, int port) {
    if (port < 1 || port > 65535)
        m_throw_named(vm, "RangeError",
                      "Port should be > 0 and < 65536. Received %d.", port);
    if (host[0] == '\0')
        m_throw_named(vm, "Error",
                      "net sockets dial tcp host:port only "
                      "(empty host; and path/pipe sockets are not in "
                      "the Mikro profile)");
    if (strcmp(host, "localhost") != 0) {
        struct in_addr probe;
        if (inet_pton(AF_INET, host, &probe) != 1)
            m_throw_named(vm, "Error",
                          "net sockets dial numeric IPv4 or localhost only "
                          "'%s' needs the edge tier (tls/dns)", host);
    }
}

static void sock_build_props(MObject* sock, const char* host, int port) {
    m_object_set(sock, intern_key("remoteAddress"),
                 m_ptr_value(m_string_ascii(host)));
    m_object_set(sock, intern_key("remotePort"), m_number_value((double)port));
    m_object_set(sock, intern_key("remoteFamily"),
                 m_ptr_value(m_string_ascii("IPv4")));
}

/* the host-arg copy: net_view's scratch and the destination are
 * separate buffers — snprintf(buf, "%s", buf) is overlapping-destination
 * ub. Copy through a scratch buffer. */
static const char* sock_host_arg(VM* vm, MValue v, char* hostBuf, size_t hostCap) {
    if (m_as_string(v)->len >= hostCap)
        m_throw_named(vm, "TypeError", "host too long");
    char tmp[512];
    int hh = 0;
    const char* hs = net_view(m_as_string(v), tmp, sizeof tmp, &hh);
    /* the length guard above already proves hs fits hostCap; the
     * precision keeps GCC from proving otherwise (musl's -Wformat-
     * truncation) and can never truncate for real */
    snprintf(hostBuf, hostCap, "%.*s", (int)(hostCap > 1 ? hostCap - 1 : 0), hs);
    if (hh) free((void*)hs);
    return hostBuf;
}

/* parse (opts[, listener]) | (port[, host][, listener]) into a dial
 * target; the shared body of createConnection and Socket.connect */
static void sock_parse_target(VM* vm, MValue* args, uint32_t argc,
                              const char** host, char* hostBuf, size_t hostCap,
                              int* port, MValue* listener, int* allowHalfOpen) {
    *host = "localhost";
    *port = -1;
    *listener = M_UNDEFINED;
    *allowHalfOpen = 0;
    if (argc >= 1 && m_is_obj(args[0])) {
        MObject* o = m_as_obj(args[0]);
        MValue pv = m_object_get(o, intern_key("port"));
        MValue hv = m_object_get(o, intern_key("host"));
        MValue patv = m_object_get(o, intern_key("path"));
        if (m_is_string(patv) && m_as_string(patv)->len > 0)
            m_throw_named(vm, "Error",
                          "net sockets dial tcp host:port only "
                          "(path/pipe sockets are not in the Mikro profile)");
        if (!m_is_number(pv))
            m_throw_named(vm, "TypeError",
                          "net.connect requires a numeric port");
        *port = (int)m_as_double(pv);
        MValue aho = m_object_get(o, intern_key("allowHalfOpen"));
        if (aho == M_TRUE) *allowHalfOpen = 1;
        if (m_is_string(hv)) {
            *host = sock_host_arg(vm, hv, hostBuf, hostCap);
        }
        for (uint32_t k = 1; k < argc; k++)
            if (m_is_fn(args[k])) { *listener = args[k]; break; }
    } else if (argc >= 1 && m_is_number(args[0])) {
        *port = (int)m_as_double(args[0]);
        if (argc >= 2 && m_is_string(args[1])) {
            *host = sock_host_arg(vm, args[1], hostBuf, hostCap);
        }
        for (uint32_t k = 1; k < argc; k++)
            if (m_is_fn(args[k])) { *listener = args[k]; break; }
    } else {
        m_throw_named(vm, "TypeError",
                      "net.connect requires options or a port number");
    }
}

/* dial + adopt an existing socket object (createConnection builds one
 * fresh; Socket.prototype.connect adopts `this`) */
static void sock_adopt(VM* vm, MObject* sock, const char* host, int port,
                       MValue listener, int aho) {
    sock_dial_check(vm, host, port);
    int slot = slot_free();
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (slot < 0) {
        if (fd >= 0) close(fd);
        m_throw_named(vm, "Error", "too many sockets (profile bound)");
    }
    if (fd < 0) m_throw_named(vm, "Error", "socket() failed");
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    const char* ip = strcmp(host, "localhost") == 0 ? "127.0.0.1" : host;
    inet_pton(AF_INET, ip, &sa.sin_addr);
    int rc = connect(fd, (struct sockaddr*)&sa, sizeof sa);
    int cErr = (rc == 0) ? 0 : (errno == EINPROGRESS ? 0 : errno);
    MConn* c = conn_alloc();
    c->active = 1;
    c->client = 1;
    c->connecting = cErr ? 0 : 1;
    c->fd = fd;
    c->server = M_UNDEFINED;
    c->socketV = M_UNDEFINED;
    c->writeCbCount = 0;
    c->rcap = 8192;
    c->rbuf = malloc(c->rcap);
    if (!c->rbuf) m_fatal("out of memory");
    snprintf(c->remote, sizeof c->remote, "%s", ip);
    c->remotePort = port;
    c->socketV = m_obj_value(sock);
    sConns[slot] = c;
    m_object_set(sock, hidden_key("k"), m_number_value((double)slot));
    sock_build_props(sock, host, port);
    /* pre-registered encoding (setEncoding before connect) */
    MValue enc = m_object_get(sock, hidden_key("enc"));
    if (m_is_number(enc)) c->encoding = m_as_double(enc) == 1.0;
    MValue ahov = m_object_get(sock, hidden_key("aho"));
    c->allowHalfOpen = (ahov == M_TRUE) ? 1 : aho; /* socket prop wins */
    if (m_is_fn(listener)) {
        MValue once = m_object_get(sock, intern_key("once"));
        if (m_is_fn(once)) {
            MValue la[2] = {m_ptr_value(m_string_ascii("connect")), listener};
            m_call_value(vm, once, m_obj_value(sock), la, 2);
        }
    }
    if (cErr) {
        /* the dial refused synchronously (loopback can): node queues the
         * error for the next tick; mikro-out-of-profile row: the refusal emits
         * in the call — deterministic, pinned in the gate corpus */
        sock_emit_error(vm, c, cErr);
        sock_emit_close(vm, c, 1);
        conn_destroy(vm, c); /* frees and unlinks */
        return;
    }
    if (loop_add(fd, MIKRO_POLL_READ | MIKRO_POLL_WRITE) != 0) {
        /* can't track the fd — fail like a dial error, don't leak */
        sock_emit_error(vm, c, ENOMEM);
        sock_emit_close(vm, c, 1);
        conn_destroy(vm, c); /* frees and unlinks */
        return;
    }
}

/* ───────────── : the WebSocket upgrade ───────────── */

/* find a header value in the parsed kvs (names lowercased at parse);
 * copies into out (NUL-terminated). Returns 1 when present. */
static int kv_find(MConn* c, const char* name, char* out, size_t outCap) {
    out[0] = '\0';
    if (!m_is_arr(c->headerKvs)) return 0;
    MArray* kvs = m_as_arr(c->headerKvs);
    for (uint32_t i = 0; i < kvs->len; i++) {
        MValue kv = kvs->items[i];
        if (!m_is_obj(kv)) continue;
        MObject* o = m_as_obj(kv);
        MValue n = m_object_get(o, hidden_key("n"));
        MValue v = m_object_get(o, hidden_key("v"));
        if (!m_is_string(n) || !m_is_string(v)) continue;
        char* nm = m_str_utf8dup(m_as_string(n));
        if (strcmp(nm, name) == 0) {
            char* vm2 = m_str_utf8dup(m_as_string(v));
            size_t n2 = strlen(vm2);
            if (n2 >= outCap) n2 = outCap - 1;
            memcpy(out, vm2, n2);
            out[n2] = '\0';
            free(vm2);
            free(nm);
            return 1;
        }
        free(nm);
    }
    return 0;
}

/* case-insensitive token search with token boundaries —
 * "keep-alive, Upgrade" contains the upgrade token; "upgrade-insecure"
 * does not match "upgrade" when delimited by token chars */
static int token_contains_ci(const char* value, const char* token) {
    size_t tl = strlen(token);
    size_t vl = strlen(value);
    for (size_t i = 0; i + tl <= vl; i++) {
        int ok = 1;
        for (size_t j = 0; j < tl; j++) {
            char a = value[i + j], b = token[j];
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) { ok = 0; break; }
        }
        if (ok) {
            int leftOk  = (i == 0 || value[i - 1] == ' ' || value[i - 1] == ',');
            int rightOk = (i + tl == vl || value[i + tl] == ' ' || value[i + tl] == ',');
            if (leftOk && rightOk) return 1;
        }
    }
    return 0;
}

/* refuse a WebSocket attempt with a plain HTTP response + close */
static void ws_refuse(VM* vm, MConn* c, int code, const char* text,
                      const char* extraHeader) {
    char buf[512];
    int n = snprintf(buf, sizeof buf,
                     "HTTP/1.1 %d Error\r\nContent-Type: text/plain\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n%s%s\r\n%s",
                     code, strlen(text), extraHeader ? extraHeader : "",
                     extraHeader ? "\r\n" : "", text);
    if (n > 0 && (size_t)n < sizeof buf)
        m_ws_write_raw(c, (const uint8_t*)buf, (size_t)n);
    conn_flush(vm, c);
    conn_destroy(vm, c);
}

/* the handshake. Returns 1 when the request was a WebSocket attempt
 * (accepted or loudly refused — the request cycle stops there) */
static int ws_upgrade_maybe(VM* vm, MConn* c) {
    char connVal[256], upgVal[256], key[256], ver[64];
    int hasConn = kv_find(c, "connection", connVal, sizeof connVal);
    int hasUpg  = kv_find(c, "upgrade", upgVal, sizeof upgVal);
    int attempt = c->httpMinor == 1 && strcmp(c->method, "GET") == 0 &&
                  hasConn && token_contains_ci(connVal, "upgrade") &&
                  hasUpg && token_contains_ci(upgVal, "websocket");
    if (!attempt) return 0;
    if (m_ws_active_count() >= 16) {
        ws_refuse(vm, c, 503, "too many websocket connections", NULL);
        return 1;
    }
    /* no upgrade listener → loud refusal, node's destroy made audible */
    int hasListener = 0;
    if (m_is_obj(c->server)) {
        MValue mv = m_object_get(m_as_obj(c->server),
                                 m_ptr_value(m_string_new("\x01L", 2)));
        if (m_is_obj(mv)) {
            MValue lv = m_object_get(m_as_obj(mv),
                                     m_ptr_value(m_string_new("upgrade", 7)));
            if (m_is_arr(lv) && m_as_arr(lv)->len > 0) hasListener = 1;
        }
    }
    if (!hasListener) { ws_refuse(vm, c, 400, "no upgrade handler registered", NULL); return 1; }
    if (!kv_find(c, "sec-websocket-key", key, sizeof key) || !m_ws_key_valid(key)) {
        ws_refuse(vm, c, 400, "bad Sec-WebSocket-Key", NULL);
        return 1;
    }
    if (!kv_find(c, "sec-websocket-version", ver, sizeof ver) || strcmp(ver, "13") != 0) {
        ws_refuse(vm, c, 426, "Upgrade Required", "Sec-WebSocket-Version: 13");
        return 1;
    }
    char accept[29];
    m_ws_accept_value(key, accept);
    char head[512];
    int hn = snprintf(head, sizeof head,
                      "HTTP/1.1 101 Switching Protocols\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Accept: %s\r\n"
                      "\r\n", accept);
    if (hn <= 0 || (size_t)hn >= sizeof head) { ws_refuse(vm, c, 500, "internal error", NULL); return 1; }
    m_ws_write_raw(c, (const uint8_t*)head, (size_t)hn);
    m_ws_flush(vm, c);
    /* the connection object + the 'upgrade' emit (node's law:
     * this === the server, args (req, socket, head)) */
    /* snapshot the pipelined bytes (if any) before the head is
     * consumed — headLeft is computed against the original rbuf */
    MObject* reqo = build_req_object(vm, c);
    size_t headLeft = c->rlen - c->headLen;
    MValue headV = headLeft > 0
        ? m_buffer_value(m_buffer_new(m_string_latin1(
              (const char*)(c->rbuf + c->headLen), (uint32_t)headLeft)))
        : m_buffer_value(m_buffer_new(m_string_latin1("", 0)));
    /* the request head is history now — drop it from rbuf so the
     * frame parser sees only frame bytes (any pipelined ones stay) */
    memmove(c->rbuf, c->rbuf + c->headLen, c->rlen - c->headLen);
    c->rlen -= c->headLen;
    MValue wsV = m_ws_conn_create(vm, c);
    if (wsV == M_UNDEFINED) { ws_refuse(vm, c, 503, "too many websocket connections", NULL); return 1; }
    MValue args[3] = { m_obj_value(reqo), wsV, headV };
    m_ee_emit_n(vm, c->server, "upgrade", args, 3);
    return 1;
}

/* ───────────────────── the loop's I/O demultiplex entry ───────────────────── */

void m_net_io_ready(VM* vm, const MLoopEvent* evs, int count) {
    for (int i = 0; i < count; i++) {
        int fd = evs[i].fd;
        int ev = evs[i].revents;
        int li = listener_find(fd);
        if (li >= 0) {
            if (ev & MIKRO_POLL_READ) listener_accept(vm, li);
            continue;
        }
        if (fd == 0) { m_stdin_ready(vm, fd, ev); continue; }
        MConn** slot = conn_find(fd);
        if (!slot) {
            /* an unknown fd may be an in-flight fetch exchange
             * (connect/send/head state machine) — the substrate's
             * fifth consumer, or a streaming fetch body, or an
             * SSE connection */
            m_fetch_exchange_ready(vm, fd, ev);
            m_fetch_body_ready(vm, fd, ev);
            m_eventsource_ready(vm, fd, ev);
            continue;
        }
        MConn* c = *slot;
        if (c->client) {
            /* the live path */
            if (ev & MIKRO_POLL_WRITE) {
                if (c->connecting) {
                    int soerr = 0;
                    socklen_t sl = sizeof soerr;
                    getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
                    c->connecting = 0;
                    if (soerr == 0) {
                        loop_mod(c->fd, MIKRO_POLL_READ);
                        if (m_is_obj(c->socketV))
                            m_ee_emit_n(vm, c->socketV, "connect", NULL, 0);
                        m_jobs_drain(vm);
                    } else {
                        sock_emit_error(vm, c, soerr);
                        sock_emit_close(vm, c, 1);
                        conn_destroy(vm, c);
                        continue;
                    }
                } else {
                    conn_flush(vm, c);
                }
            }
            if (!c->active || c->stale) continue;
            if (ev & MIKRO_POLL_READ) client_on_read(vm, c);
            continue;
        }
        if (ev & MIKRO_POLL_READ) conn_on_read(vm, c);
        if (!c->active || c->stale) continue;
        if (ev & MIKRO_POLL_WRITE) conn_flush(vm, c);
    }
}

static const char* type_name(MValue v) {
    if (v == M_UNDEFINED) return "undefined";
    if (v == M_NULL) return "null";
    if (m_is_string(v)) return "string";
    if (m_is_number(v)) return "number";
    if (v == M_TRUE || v == M_FALSE) return "boolean";
    if (m_is_fn(v)) return "function";
    return "object";
}

/* Header values that are integers are the common case (Content-Length
 * and friends). glibc/macOS snprintf routes %.14g and %zu through
 * vfprintf's floating-point engine — a measured hotspot — so integers
 * take a plain decimal loop and only non-integers fall back. */
static int put_u64(char* b, unsigned long long v) {
    char t[24];
    int n = 0;
    do { t[n++] = (char)('0' + (int)(v % 10)); v /= 10; } while (v);
    for (int i = 0; i < n; i++) b[i] = t[n - 1 - i];
    return n;
}

/* UTF-8 length/write without an allocation: header names and values
 * are almost always ASCII. The non-ASCII shapes mirror value.c's
 * encoder exactly (surrogate pairs combine, lone halves keep their
 * natural 3-byte form). */
static size_t units_utf8_len(const MString* s) {
    size_t n = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        uint32_t u = s->units[i];
        if (u < 0x80) n += 1;
        else if (u < 0x800) n += 2;
        else if (u >= 0xD800 && u <= 0xDBFF && i + 1 < s->len &&
                 s->units[i + 1] >= 0xDC00 && s->units[i + 1] <= 0xDFFF) {
            n += 4;
            i++;
        } else n += 3;
    }
    return n;
}

static size_t put_units_utf8(uint8_t* d, const MString* s) {
    size_t o = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        uint32_t u = s->units[i];
        if (u < 0x80) {
            d[o++] = (uint8_t)u;
        } else if (u < 0x800) {
            d[o++] = (uint8_t)(0xC0 | (u >> 6));
            d[o++] = (uint8_t)(0x80 | (u & 0x3F));
        } else if (u >= 0xD800 && u <= 0xDBFF && i + 1 < s->len &&
                   s->units[i + 1] >= 0xDC00 && s->units[i + 1] <= 0xDFFF) {
            uint32_t cp = 0x10000 + ((u - 0xD800) << 10) +
                          (s->units[i + 1] - 0xDC00);
            d[o++] = (uint8_t)(0xF0 | (cp >> 18));
            d[o++] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
            d[o++] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
            d[o++] = (uint8_t)(0x80 | (cp & 0x3F));
            i++;
        } else {
            d[o++] = (uint8_t)(0xE0 | (u >> 12));
            d[o++] = (uint8_t)(0x80 | ((u >> 6) & 0x3F));
            d[o++] = (uint8_t)(0x80 | (u & 0x3F));
        }
    }
    return o;
}

static int fmt_header_num(char* b, size_t cap, double d) {
    /* NUL-terminates: callers keep the buffer as a C string */
    if (isfinite(d) && d == trunc(d) && d > -1e15 && d < 1e15) {
        int n;
        if (d < 0) {
            b[0] = '-';
            n = 1 + put_u64(b + 1, (unsigned long long)(-d));
        } else {
            n = put_u64(b, (unsigned long long)d);
        }
        b[n] = 0;
        return n;
    }
    int n = snprintf(b, cap, "%.14g", d);
    return n > 0 ? n : 0;
}

/* ───────────────────── res helpers ───────────────────── */

static MObject* res_this(VM* vm, MValue thisv, const char* who) {
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "Response.prototype.%s called on an incompatible receiver", who);
    MObject* o = m_as_obj(thisv);
    MValue c = m_object_get(o, hidden_key("c"));
    if (!m_is_number(c))
        m_throw_named(vm, "TypeError", "Response.prototype.%s called on an incompatible receiver", who);
    return o;
}

static int res_flag(MObject* res, const char* key) {
    MValue v = m_object_get(res, hidden_key(key));
    return m_is_number(v) && m_as_double(v) == 1.0;
}

static void res_set_flag(MObject* res, const char* key, int on) {
    m_object_set(res, hidden_key(key), m_number_value(on ? 1.0 : 0.0));
}

/* hlist operations (shared by setHeader + writeHead) */
static void res_hlist_set(MObject* res, const char* name, size_t nlen,
                          const char* value) {
    MValue hv = m_object_get(res, hidden_key("hl"));
    MArray* hl = m_is_arr(hv) ? m_as_arr(hv) : NULL;
    if (!hl) {
        hl = m_array_new();
        m_object_set(res, hidden_key("hl"), m_arr_value(hl));
    }
    /* case-insensitive replace-in-place (first match) */
    for (uint32_t i = 0; i < hl->len; i++) {
        MValue e = hl->items[i];
        if (!m_is_obj(e)) continue;
        MValue en = m_object_get(m_as_obj(e), hidden_key("n"));
        if (!m_is_string(en)) continue;
        MString* es = m_as_string(en);
        if (es->len != nlen) continue;
        int eq = 1;
        for (size_t j = 0; j < nlen; j++) {
            char a = (char)es->units[j], b = name[j];
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) { eq = 0; break; }
        }
        if (eq) {
            m_object_set(m_as_obj(e), hidden_key("v"),
                         m_ptr_value(m_string_new(value, (uint32_t)strlen(value))));
            return;
        }
    }
    MObject* entry = m_object_new();
    m_object_set(entry, hidden_key("n"),
                 m_ptr_value(m_string_new(name, (uint32_t)nlen)));
    m_object_set(entry, hidden_key("v"),
                 m_ptr_value(m_string_new(value, (uint32_t)strlen(value))));
    m_array_set(hl, hl->len, m_obj_value(entry));
}

static int valid_header_name(const char* n, size_t len) {
    if (len == 0) return 0;
    for (size_t i = 0; i < len; i++) {
        char ch = n[i];
        unsigned char u = (unsigned char)ch;
        if (u <= 32 || u >= 127) return 0;
        switch (ch) {
            case '(': case ')': case '<': case '>': case '@': case ',':
            case ';': case ':': case '\\': case '"': case '/': case '[':
            case ']': case '?': case '=': case '{': case '}': case ' ':
                return 0;
            default: break;
        }
    }
    return 1;
}

static int header_value_ok(const char* v) {
    for (const char* p = v; *p; p++)
        if (*p == '\r' || *p == '\n') return 0;
    return 1;
}

static MValue native_res_set_header(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MObject* res = res_this(vm, thisv, "setHeader");
    if (res_flag(m_as_obj(thisv), "\x01wh") || res_flag(m_as_obj(thisv), "\x01" "en"))
        m_throw_named(vm, "Error", "Cannot set headers after they are sent to the client");
    if (argc < 2 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "Response.prototype.setHeader requires (name, value)");
    MString* name = (MString*)m_as_ptr(args[0]);
    char nbuf[512];
    int nh = 0, vh = 0;
    const char* ns = net_view(name, nbuf, sizeof nbuf, &nh);
    if (!valid_header_name(ns, strlen(ns))) {
        m_throw_named(vm, "TypeError", "Invalid header name \"%s\"", ns);
        if (nh) free((void*)ns); /* unreachable; kept symmetric */
    }
    /* value: string or number — both land as bounded C views */
    char vbuf[8192];
    const char* vs = NULL;
    if (m_is_string(args[1])) {
        vs = net_view((MString*)m_as_ptr(args[1]), vbuf, sizeof vbuf, &vh);
    } else if (m_is_number(args[1])) {
        fmt_header_num(vbuf, sizeof vbuf, m_as_double(args[1]));
        vs = vbuf;
    } else {
        m_throw_named(vm, "TypeError",
                      "The \"value\" argument must be of type string or number. Received type %s",
                      type_name(args[1]));
    }
    if (!header_value_ok(vs)) {
        const char* msg1 = vs, *msg2 = ns;
        (void)msg1; (void)msg2;
        if (vh) free((void*)vs);
        vs = NULL;
        if (nh) free((void*)ns);
        ns = NULL;
        m_throw_named(vm, "TypeError", "Invalid value for header");
    }
    res_hlist_set(res, ns, strlen(ns), vs);
    if (vh) free((void*)vs);
    if (nh) free((void*)ns);
    return thisv;
}

static MValue native_res_write_head(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MObject* res = res_this(vm, thisv, "writeHead");
    if (res_flag(res, "\x01wh") || res_flag(res, "\x01" "en"))
        m_throw_named(vm, "Error", "Cannot set headers after they are sent to the client");
    if (argc < 1)
        m_throw_named(vm, "TypeError", "Response.prototype.writeHead requires a status code");
    double sd = m_to_number_value(vm, args[0]);
    if (isnan(sd) || sd < 100 || sd > 999)
        m_throw_named(vm, "RangeError", "Invalid status code: %g", sd);
    m_object_set(res, intern_key("statusCode"), m_number_value(sd));
    if (argc >= 2 && m_is_obj(args[1])) {
        MObject* h = m_as_obj(args[1]);
        for (uint32_t i = 0; i < h->count; i++) {
            MValue k = h->props[i].key;
            if (!m_is_string(k)) continue;
            MString* ks = (MString*)m_as_ptr(k);
            if (ks->len > 0 && ks->units[0] == 0x01) continue;
            char kbuf[512];
            int kh2 = 0;
            const char* ns = net_view(ks, kbuf, sizeof kbuf, &kh2);
            size_t nlen2 = strlen(ns);
            if (!valid_header_name(ns, nlen2))
                m_throw_named(vm, "TypeError", "Invalid header name \"%s\"", ns);
            MValue v = h->props[i].val;
            char vbuf[8192];
            const char* vs = NULL;
            int vh2 = 0;
            if (m_is_string(v)) {
                vs = net_view((MString*)m_as_ptr(v), vbuf, sizeof vbuf, &vh2);
            } else if (m_is_number(v)) {
                fmt_header_num(vbuf, sizeof vbuf, m_as_double(v));
                vs = vbuf;
            } else {
                m_throw_named(vm, "TypeError", "Invalid value for header \"%s\"", ns);
            }
            if (!header_value_ok(vs))
                m_throw_named(vm, "TypeError", "Invalid value for header \"%s\"", ns);
            res_hlist_set(res, ns, nlen2, vs);
            if (vh2) free((void*)vs);
            if (kh2) free((void*)ns);
        }
    }
    res_set_flag(res, "\x01wh", 1);
    res_set_flag(res, "\x01" "fh", 1); /* writeHead flushed the head —
        node-26's wire law: setHeader+end(body) keeps Content-Length, but writeHead
        + any end/write frames go chunked (the head is on the wire, data
        after a head-without-CL has no other framing) */
    return thisv;
}

/* ————— the G2 live tier. write-then-return enters live
 * mode: the head lands on the wire at dispatch return, every later
 * res.write() appends one chunk frame through the same opportunistic
 * epollout path net sockets use, and end() sends the terminal and
 * closes. Live responses frame chunked + Connection: close (no
 * keep-alive resume). ————— */

/* the res->conn lookup for the live path (active conns only; the
 * write-on-dead-conn case throws the socket family's law) */
static MConn* live_conn_of(VM* vm, MObject* res) {
    MValue cv = m_object_get(res, hidden_key("c"));
    if (m_is_number(cv)) {
        uint32_t idx = (uint32_t)m_as_double(cv);
        if (idx >= 1 && idx <= (uint32_t)sMaxConn && sConns[idx - 1] &&
            sConns[idx - 1]->active && !sConns[idx - 1]->stale)
            return sConns[idx - 1];
    }
    m_throw_named(vm, "Error", "Socket is closed");
}

/* one chunk frame: %x\r\n <bytes> \r\n (strings as UTF-8, buffers
 * unit-per-byte — the end()-path conversion rules) */
static void live_frame_bytes(VM* vm, MConn* c, MValue chunk) {
    uint8_t* bytes = NULL;
    size_t n = 0;
    char* scratch = NULL;
    if (m_is_string(chunk)) {
        uint32_t sn = 0;
        scratch = m_string_utf8(m_as_ptr(chunk), &sn);
        bytes = (uint8_t*)scratch;
        n = sn;
    } else if (m_is_buffer(chunk)) {
        MBuffer* b = m_as_buffer(chunk);
        scratch = malloc(b->data->len ? b->data->len : 1);
        if (!scratch) m_fatal("out of memory");
        for (uint32_t i = 0; i < b->data->len; i++)
            scratch[i] = (char)(uint8_t)b->data->units[i];
        bytes = (uint8_t*)scratch;
        n = b->data->len;
    } else if (m_is_typedarray(chunk) || m_is_dataview(chunk) ||
               m_is_arraybuffer(chunk)) {
        uint32_t n32 = 0;
        scratch = (char*)m_bytes_of_ta(chunk, &n32);
        bytes = (uint8_t*)scratch;
        n = n32;
    } else {
        m_throw_named(vm, "TypeError",
                      "The \"chunk\" argument must be of type string, "
                      "an instance of Buffer or a TypedArray.");
    }
    char lenLine[24];
    int ln = snprintf(lenLine, sizeof lenLine, "%zx\r\n", n);
    uint8_t* p = conn_reserve(c, (size_t)ln + n + 2);
    memcpy(p, lenLine, (size_t)ln);
    memcpy(p + ln, bytes, n);
    p[ln + n] = '\r';
    p[ln + n + 1] = '\n';
    free(scratch);
}

static void res_append_chunk(VM* vm, MValue resV, MValue chunk) {
    MObject* res = m_as_obj(resV);
    MValue hv = m_object_get(res, hidden_key("bd"));
    MArray* bd = m_is_arr(hv) ? m_as_arr(hv) : NULL;
    if (!bd) {
        bd = m_array_new();
        m_object_set(res, hidden_key("bd"), m_arr_value(bd));
    }
    if (m_is_string(chunk)) {
        MString* s = (MString*)m_as_ptr(chunk);
        m_array_set(bd, bd->len, m_ptr_value(m_string_units(s->units, s->len)));
        return;
    }
    if (m_is_buffer(chunk)) {
        MBuffer* b = m_as_buffer(chunk);
        /* byte-string copy: unit-for-unit (values are 0x00-0xFF) */
        m_array_set(bd, bd->len,
                    m_buffer_value(m_buffer_new(m_string_units(b->data->units, b->data->len))));
        return;
    }
    if (m_is_typedarray(chunk) || m_is_dataview(chunk) ||
        m_is_arraybuffer(chunk)) {
        uint32_t n32 = 0;
        uint8_t* bytes = m_bytes_of_ta(chunk, &n32);
        m_array_set(bd, bd->len, m_buffer_from_bytes(bytes, n32));
        free(bytes);
        return;
    }
    m_throw_named(vm, "TypeError",
                  "The \"chunk\" argument must be of type string, an instance of Buffer or a TypedArray. Received type %s",
                  type_name(chunk));
}

static MValue native_res_write(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MObject* res = res_this(vm, thisv, "write");
    if (res_flag(res, "\x01" "en"))
        m_throw_named(vm, "Error", "write after end");
    if (res_flag(res, "\x01lv")) {
        /* one frame per late write, on the wire now */
        if (argc >= 1 && args[0] != M_UNDEFINED) {
            MConn* c = live_conn_of(vm, res);
            live_frame_bytes(vm, c, args[0]);
            conn_flush(vm, c);
        }
        return M_TRUE;
    }
    if (!res_flag(res, "\x01wh"))
        res_set_flag(res, "\x01wh", 1);   /* implicit writeHead (Node) */
    if (argc >= 1 && args[0] != M_UNDEFINED)
        res_append_chunk(vm, thisv, args[0]);
    return M_TRUE;
}

static const char* reason_phrase(int code) {
    switch (code) {
        case 100: return "Continue";
        case 101: return "Switching Protocols";
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        case 414: return "URI Too Long";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 505: return "HTTP Version Not Supported";
        default: return "";
    }
}

static MValue native_res_end(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MObject* res = res_this(vm, thisv, "end");
    if (res_flag(res, "\x01" "en")) return thisv;
    if (res_flag(res, "\x01lv")) {
        /* the live terminal — final frame, the 0 line, and
         * the connection closes after flush (no keep-alive resume) */
        MConn* c = live_conn_of(vm, res);
        if (argc >= 1 && args[0] != M_UNDEFINED)
            live_frame_bytes(vm, c, args[0]);
        conn_queue(c, (const uint8_t*)"0\r\n\r\n", 5);
        res_set_flag(res, "\x01" "en", 1);
        c->closeAfterFlush = 1;
        conn_flush(vm, c);
        return thisv;
    }
    /* — node's wire rule: any data write before end()
     * (and no user Content-Length) switches the response to chunked
     * framing; a lone end(body) keeps the exact Content-Length. The
     * count must read the buffer before end's own chunk appends */
    size_t priorWrites = 0;
    {
        MValue pv = m_object_get(res, hidden_key("bd"));
        if (m_is_arr(pv)) priorWrites = m_as_arr(pv)->len;
    }
    if (argc >= 1 && args[0] != M_UNDEFINED)
        res_append_chunk(vm, thisv, args[0]);
    res_set_flag(res, "\x01" "en", 1);
    res_set_flag(res, "\x01wh", 1);

    /* status */
    MValue sc = m_object_get(res, intern_key("statusCode"));
    double sd = m_is_number(sc) ? m_as_double(sc) : 200.0;
    if (isnan(sd) || sd < 100 || sd > 999)
        m_throw_named(vm, "RangeError", "Invalid status code: %g", sd);
    int status = (int)sd;
    int bodiless = (status >= 100 && status < 200) || status == 204 || status == 304;

    /* locate the conn */
    MConn* c = NULL;
    MValue cv = m_object_get(res, hidden_key("c"));
    if (m_is_number(cv)) {
        uint32_t idx = (uint32_t)m_as_double(cv);
        if (idx >= 1 && idx <= (uint32_t)sMaxConn && sConns[idx - 1] &&
            sConns[idx - 1]->active && !sConns[idx - 1]->stale)
            c = sConns[idx - 1];
    }
    /* HEAD: headers identical to GET, but no body bytes ever go out
     * (node-true: Content-Length only when the user set it) */
    int isHead = c && memcmp(c->method, "HEAD", 4) == 0 && c->method[4] == '\0';

    /* body bytes */
    size_t bodyLen = 0, bodyCap = 64;
    uint8_t* body = malloc(bodyCap);
    if (!body) m_fatal("out of memory");
    MValue bdv = m_object_get(res, hidden_key("bd"));
    if (m_is_arr(bdv)) {
        MArray* bd = m_as_arr(bdv);
        for (uint32_t i = 0; i < bd->len; i++) {
            MValue chunk = bd->items[i];
            const uint8_t* bytes = NULL;
            size_t n = 0;
            /* string chunks encode to the wire's UTF-8 (a scratch ring
             * holds the newest four views; bodies live one request);
             * Buffer chunks are byte-strings viewed directly */
            static char* sWire[4];
            static int sWireRot;
            if (m_is_string(chunk)) {
                free(sWire[sWireRot]);
                uint32_t sn = 0;
                sWire[sWireRot] = m_string_utf8((MString*)m_as_ptr(chunk), &sn);
                bytes = (const uint8_t*)sWire[sWireRot];
                n = sn;
                sWireRot = (sWireRot + 1) % 4;
            } else if (m_is_buffer(chunk)) {
                /* byte-string payload: pack per-unit bytes into the ring */
                MBuffer* b = m_as_buffer(chunk);
                char* packed = malloc(b->data->len ? b->data->len : 1);
                if (!packed) m_fatal("out of memory");
                for (uint32_t i = 0; i < b->data->len; i++)
                    packed[i] = (char)(uint8_t)b->data->units[i];
                free(sWire[sWireRot]);
                sWire[sWireRot] = packed;
                bytes = (const uint8_t*)packed;
                n = b->data->len;
                sWireRot = (sWireRot + 1) % 4;
            } else {
                continue;
            }
            if (bodyLen + n > bodyCap) {
                while (bodyCap < bodyLen + n) bodyCap *= 2;
                uint8_t* grown = realloc(body, bodyCap);
                if (!grown) m_fatal("out of memory");
                body = grown;
            }
            memcpy(body + bodyLen, bytes, n);
            bodyLen += n;
        }
    }

    /* gather user headers; detect implicit-suppressors */
    int userCL = 0, userConn = 0, userTE = 0;
    MValue hv = m_object_get(res, hidden_key("hl"));
    MArray* hl = m_is_arr(hv) ? m_as_arr(hv) : NULL;
    if (hl)
        for (uint32_t i = 0; i < hl->len; i++) {
            MValue e = hl->items[i];
            if (!m_is_obj(e)) continue;
            MValue en = m_object_get(m_as_obj(e), hidden_key("n"));
            if (!m_is_string(en)) continue;
            MString* es = (MString*)m_as_ptr(en);
            char low[32];
            size_t n2 = es->len < sizeof low - 1 ? es->len : sizeof low - 1;
            for (size_t j = 0; j < n2; j++) {
                char ch = (char)es->units[j];
                low[j] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 32) : ch;
            }
            low[n2] = 0;
            if (strcmp(low, "content-length") == 0) userCL = 1;
            else if (strcmp(low, "connection") == 0) userConn = 1;
            else if (strcmp(low, "transfer-encoding") == 0) userTE = 1;
        }

    /* keep-alive decision: request httpVersion + Connection header */
    int ka = 0;
    if (c) ka = (c->httpMinor == 1 && !c->connClose) || (c->httpMinor == 0 && c->kaFlag);
    int closing = 0;
    MObject* srv = c && m_is_obj(c->server) ? m_as_obj(c->server) : NULL;
    if (srv) {
        MValue cl = m_object_get(srv, hidden_key("closing"));
        closing = m_is_number(cl) && m_as_double(cl) == 1.0;
    }

    /* serialize — pass 1: compute the exact size */
    const char* reason = reason_phrase(status);
    char head[64];
    int hn = snprintf(head, sizeof head, "HTTP/1.1 %d %s\r\n", status, reason);
    size_t outSize = (size_t)hn + 2 /* final CRLF */;
    if (hl)
        for (uint32_t i = 0; i < hl->len; i++) {
            MValue e = hl->items[i];
            if (!m_is_obj(e)) continue;
            MValue en = m_object_get(m_as_obj(e), hidden_key("n"));
            MValue ev = m_object_get(m_as_obj(e), hidden_key("v"));
            if (!m_is_string(en) || !m_is_string(ev)) continue;
            outSize += units_utf8_len(m_as_string(en)) +
                       units_utf8_len(m_as_string(ev)) + 4; /* "n: v\r\n" */
        }
    if (!userCL && !bodiless && !isHead) outSize += 64;   /* Content-Length: digits */
    if (!userConn) outSize += 32;              /* Connection: word */
    if (!bodiless && !isHead) outSize += bodyLen + 1;
    /* — node's wire rule: any data write before end()
     * (no explicit Content-Length, the user not steering Transfer-
     * Encoding themselves) switches the response to chunked framing:
     * one frame per res.write() chunk, end's own chunk the last, then
     * the 0-terminal. A lone end(body) keeps the exact Content-Length
     * (micro's law — node's too). Bodiless
     * statuses (204/304/1xx) never chunk. The frame granularity is
     * where node's socket layer may coalesce back-to-back writes —
     * nondeterministic in node, one-frame-per-write in mikro, a
     * difference no HTTP client can observe through de-chunking */
    {
        MValue dv = m_object_get(res, hidden_key("bd"));
        uint32_t nChunks = m_is_arr(dv) ? m_as_arr(dv)->len : 0;
        int chunked = (priorWrites >= 1 || res_flag(res, "\x01" "fh")) &&
                      !userCL && !userTE && !bodiless && !isHead;
        if (chunked) outSize += 48u * (size_t)(nChunks + 2) + 16;
    }

    /* pass 2: emit */
    uint8_t* out = c ? conn_reserve(c, outSize) : malloc(outSize);
    if (!out) m_fatal("out of memory");
    size_t o = 0;
    memcpy(out + o, head, (size_t)hn);
    o += (size_t)hn;
    if (hl)
        for (uint32_t i = 0; i < hl->len; i++) {
            MValue e = hl->items[i];
            if (!m_is_obj(e)) continue;
            MValue en = m_object_get(m_as_obj(e), hidden_key("n"));
            MValue ev = m_object_get(m_as_obj(e), hidden_key("v"));
            if (!m_is_string(en) || !m_is_string(ev)) continue;
            MString* es = (MString*)m_as_ptr(en);
            MString* vs = (MString*)m_as_ptr(ev);
            /* the wire header emit: both sides to UTF-8 bytes —
             * fresh scratch per pair, freed immediately (responses
             * carry a dozen headers, not a hot path) */
            o += put_units_utf8(out + o, es);
            out[o++] = ':';
            out[o++] = ' ';
            o += put_units_utf8(out + o, vs);
            out[o++] = '\r';
            out[o++] = '\n';
        }
    int chunked = (priorWrites >= 1 || res_flag(res, "\x01" "fh")) &&
                  !userCL && !userTE && !bodiless && !isHead;
    if (chunked) {
        static const char teHdr[] = "Transfer-Encoding: chunked\r\n";
        memcpy(out + o, teHdr, sizeof teHdr - 1);
        o += sizeof teHdr - 1;
    } else if (!userCL && !bodiless && !isHead) {
        static const char clPrefix[] = "Content-Length: ";
        memcpy(out + o, clPrefix, sizeof clPrefix - 1);
        o += sizeof clPrefix - 1;
        o += (size_t)put_u64((char*)out + o, (unsigned long long)bodyLen);
        out[o++] = '\r';
        out[o++] = '\n';
    }
    if (!userConn) {
        int w = snprintf((char*)out + o, outSize - o,
                         "Connection: %s\r\n", ka && !closing ? "keep-alive" : "close");
        o += (size_t)w;
    }
    out[o++] = '\r';
    out[o++] = '\n';
    if (chunked) {
        /* one frame per chunk — the bd array iterated directly; each
         * chunk converts fresh (strings to UTF-8, buffers to packed
         * bytes), matching the CL-path assembly's rules */
        MValue dv = m_object_get(res, hidden_key("bd"));
        MArray* bd2 = m_is_arr(dv) ? m_as_arr(dv) : NULL;
        if (bd2) {
            for (uint32_t i = 0; i < bd2->len; i++) {
                MValue chunk = bd2->items[i];
                const uint8_t* bytes = NULL;
                size_t n = 0;
                char* scratch = NULL;
                if (m_is_string(chunk)) {
                    uint32_t sn = 0;
                    scratch = m_string_utf8((MString*)m_as_ptr(chunk), &sn);
                    bytes = (const uint8_t*)scratch;
                    n = sn;
                } else if (m_is_buffer(chunk)) {
                    MBuffer* b = m_as_buffer(chunk);
                    scratch = malloc(b->data->len ? b->data->len : 1);
                    if (!scratch) m_fatal("out of memory");
                    for (uint32_t k = 0; k < b->data->len; k++)
                        scratch[k] = (char)(uint8_t)b->data->units[k];
                    bytes = (const uint8_t*)scratch;
                    n = b->data->len;
                } else if (m_is_typedarray(chunk) || m_is_dataview(chunk) ||
                           m_is_arraybuffer(chunk)) {
                    uint32_t n32 = 0;
                    scratch = (char*)m_bytes_of_ta(chunk, &n32);
                    bytes = (const uint8_t*)scratch;
                    n = n32;
                } else {
                    continue;
                }
                int fw = snprintf((char*)out + o, 24, "%zX\r\n", (size_t)n);
                o += (size_t)fw;
                memcpy(out + o, bytes, n);
                o += n;
                out[o++] = '\r';
                out[o++] = '\n';
                free(scratch);
            }
        }
        static const char term[] = "0\r\n\r\n";
        memcpy(out + o, term, sizeof term - 1);
        o += sizeof term - 1;
    } else if (bodiless || isHead) {
        /* headers-only framing (204/304/1xx/HEAD): never a body.
         * A user-steered Transfer-Encoding header would make the
         * framing truncated — complete it with the zero terminal */
        if (userTE) {
            static const char term2[] = "0\r\n\r\n";
            memcpy(out + o, term2, sizeof term2 - 1);
            o += sizeof term2 - 1;
        }
    } else if (bodyLen > 0) {
        memcpy(out + o, body, bodyLen);
        o += bodyLen;
    }

    free(body);

    if (c) {
        if (!ka || closing) c->closeAfterFlush = 1;
        if (o < outSize) c->wlen -= outSize - o; /* trim the upper bound */
        conn_flush(vm, c);
    } else {
        free(out);
    }
    return thisv;
}


/* ───────────────────── req methods (eager body delivery) ─────────────────────
 * mikro buffers the full request before dispatch, so every body event is
 * known up front. req.on(name, fn) registers the listener (via the shared
 * EventEmitter machinery) and immediately delivers the buffered events of
 * that type — exactly once per event per listener, in data/end/close order,
 * at registration time. Registration-time delivery is the only
 * delivery path.
 * Node's async interleaving is observably equivalent
 * for the listener-shape in the bundles. */

static MValue native_req_on(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "IncomingMessage.prototype.on called on an incompatible receiver");
    /* register with the shared EventEmitter machinery (listener shape:
     * once/off/removeListener/listenerCount work as usual) */
    int errIdx = -1;
    {
        uint32_t nm = 0;
        const MNativeEntry* ents = m_registry_table(MREG_EVENTS_METHODS, &nm);
        for (uint32_t i = 0; i < nm; i++)
            if (strcmp(ents[i].name, "on") == 0) { errIdx = (int)i; break; }
    }
    if (errIdx >= 0) {
        MFn* onFn = m_native_fn_at(vm, m_registry_offset(MREG_EVENTS_METHODS, (uint32_t)errIdx));
        m_call_value(vm, m_fn_value(onFn), thisv, args, argc);
    }
    if (argc < 2 || !m_is_string(args[0]) || !m_is_fn(args[1]))
        return thisv;
    MString* name = (MString*)m_as_ptr(args[0]);
    MObject* self = m_as_obj(thisv);
    if (m_string_eq_ascii(name, "data")) {
        MValue pd = m_object_get(self, hidden_key("pd"));
        if (m_is_buffer(pd))
            m_call_value(vm, args[1], thisv, &pd, 1);
        return thisv;
    }
    if (m_string_eq_ascii(name, "end")) {
        m_call_value(vm, args[1], thisv, NULL, 0);
        return thisv;
    }
    if (m_string_eq_ascii(name, "close")) {
        m_call_value(vm, args[1], thisv, NULL, 0);
        return thisv;
    }
    return thisv;
}

static const MNativeEntry kReqMethodsNatives[] = {
    {"on", native_req_on},
};
const MNativeEntry* m_req_methods_natives(uint32_t* count) {
    *count = sizeof kReqMethodsNatives / sizeof kReqMethodsNatives[0];
    return kReqMethodsNatives;
}

/* ───────────────────── server methods (listen/close/address) ───────────────────── */

static int server_marked(MObject* o) {
    MValue v = m_object_get(o, hidden_key("isserver"));
    return m_is_number(v) && m_as_double(v) == 1.0;
}

static void net_listen_error(VM* vm, MValue serverV, int errNo) {
    const char* code = errNo == EADDRINUSE ? "EADDRINUSE"
                     : errNo == EACCES ? "EACCES"
                     : errNo == EADDRNOTAVAIL ? "EADDRNOTAVAIL"
                     : "EUNKNOWN";
    const char* msg = errNo == EADDRINUSE ? "address already in use"
                    : errNo == EACCES ? "permission denied"
                    : errNo == EADDRNOTAVAIL ? "address not available"
                    : "listen failed";
    MValue a = M_UNDEFINED;
    MObject* e = m_object_new();
    m_object_set(e, m_ptr_value(m_string_new("name", 4)),
                 m_ptr_value(m_string_new("Error", 5)));
    char mbuf[64];
    snprintf(mbuf, sizeof mbuf, "listen %s: %s", code, msg);
    m_object_set(e, m_ptr_value(m_string_new("message", 7)),
                 m_ptr_value(m_string_new(mbuf, (uint32_t)strlen(mbuf))));
    m_object_set(e, m_ptr_value(m_string_new("code", 4)),
                 m_ptr_value(m_string_new(code, (uint32_t)strlen(code))));
    a = m_obj_value(e);
    /* 'error' with no listeners throws (Node's semantics) */
    m_ee_emit_n(vm, serverV, "error", &a, 1);
}

static int parse_listen_host(const char* host, struct sockaddr_storage* out,
                             int* familyOut, char* canon, size_t canonLen) {
    if (strcmp(host, "localhost") == 0) host = "127.0.0.1";
    memset(out, 0, sizeof *out);
    struct sockaddr_in* sa4 = (struct sockaddr_in*)out;
    if (inet_pton(AF_INET, host, &sa4->sin_addr) == 1) {
        sa4->sin_family = AF_INET;
        *familyOut = AF_INET;
        snprintf(canon, canonLen, "%s", host);
        return 0;
    }
    struct sockaddr_in6* sa6 = (struct sockaddr_in6*)out;
    if (strchr(host, ':') && inet_pton(AF_INET6, host, &sa6->sin6_addr) == 1) {
        sa6->sin6_family = AF_INET6;
        *familyOut = AF_INET6;
        snprintf(canon, canonLen, "%s", host);
        return 0;
    }
    return -1;
}

static MValue native_server_listen(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "Server.prototype.listen called on an incompatible receiver");
    MObject* srv = m_as_obj(thisv);
    if (!server_marked(srv))
        m_throw_named(vm, "TypeError", "Server.prototype.listen called on an incompatible receiver");
    MValue fdv = m_object_get(srv, hidden_key("fd"));
    if (m_is_number(fdv) && m_as_double(fdv) > 0)
        m_throw_named(vm, "Error", "Server is already listening");
    if (argc < 1)
        m_throw_named(vm, "TypeError", "Server.prototype.listen requires a port");

    double pd = m_to_number_value(vm, args[0]);
    if (isnan(pd) || pd < 0.0 || pd > 65535.0)
        m_throw_named(vm, "RangeError", "options.port should be >= 0 and < 65536. Received %g", pd);
    int port = (int)pd;

    const char* host = "0.0.0.0";
    char hostBuf[INET6_ADDRSTRLEN + 1];
    hostBuf[0] = 0;
    MValue cb = M_UNDEFINED;
    uint32_t ai = 1;
    if (argc > ai && m_is_string(args[ai])) {
        MString* hs = (MString*)m_as_ptr(args[ai]);
        if (hs->len >= sizeof hostBuf)
            m_throw_named(vm, "RangeError", "options.host is too long");
        char* hv2 = m_str_utf8dup(hs);
        snprintf(hostBuf, sizeof hostBuf, "%s", hv2);
        free(hv2);
        host = hostBuf;
        ai++;
    }
    if (argc > ai && m_is_fn(args[ai])) {
        cb = args[ai];
        ai++;
    }

    struct sockaddr_storage ss;
    int family;
    char canon[64];
    if (parse_listen_host(host, &ss, &family, canon, sizeof canon) != 0)
        m_throw_named(vm, "Error", "Invalid host \"%s\": numeric IPs only (DNS not in the Mikro profile)", host);
    int isHttp = 0;
    {
        MValue hv = m_object_get(srv, hidden_key("http"));
        isHttp = m_is_number(hv) && m_as_double(hv) == 1.0;
    }

    int fd = socket(family, SOCK_STREAM, 0);
    if (fd < 0) { net_listen_error(vm, thisv, errno); return thisv; }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (family == AF_INET) ((struct sockaddr_in*)&ss)->sin_port = htons((uint16_t)port);
    else ((struct sockaddr_in6*)&ss)->sin6_port = htons((uint16_t)port);
    socklen_t slen = family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6);
    if (bind(fd, (struct sockaddr*)&ss, slen) != 0 || listen(fd, 128) != 0) {
        int e = errno;
        close(fd);
        net_listen_error(vm, thisv, e);
        return thisv;
    }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    struct sockaddr_storage bound;
    socklen_t blen = sizeof bound;
    if (getsockname(fd, (struct sockaddr*)&bound, &blen) == 0) {
        if (bound.ss_family == AF_INET)
            port = ntohs(((struct sockaddr_in*)&bound)->sin_port);
        else
            port = ntohs(((struct sockaddr_in6*)&bound)->sin6_port);
    }
    loop_add(fd, MIKRO_POLL_READ);
    if (sListenerCount < NET_MAX_LISTEN) {
        sListenerFds[sListenerCount] = fd;
        sListenerHttp[sListenerCount] = (uint8_t)isHttp;
        sListenerServer[sListenerCount] = thisv;
        sListenerCount++;
    }
    m_object_set(srv, hidden_key("fd"), m_number_value((double)fd + 1));
    m_object_set(srv, hidden_key("host"),
                 m_ptr_value(m_string_new(canon, (uint32_t)strlen(canon))));
    m_object_set(srv, hidden_key("port"), m_number_value((double)port));
    m_object_set(srv, hidden_key("addrfam"),
                 m_ptr_value(m_string_new(family == AF_INET ? "IPv4" : "IPv6",
                                          (uint32_t)(family == AF_INET ? 4 : 5))));
    if (m_is_fn(cb)) {
        int threw = 0;
        MValue ret = m_call_absorbing(vm, cb, M_UNDEFINED, &threw);
        if (!threw) m_jobs_drain(vm); /* microtask boundary, as every loop cb */
        if (threw) m_throw(vm, ret);
    }
    return thisv;
}

static MValue native_server_close(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "Server.prototype.close called on an incompatible receiver");
    MObject* srv = m_as_obj(thisv);
    MValue fdv = m_object_get(srv, hidden_key("fd"));
    if (!m_is_number(fdv) || m_as_double(fdv) <= 0.0)
        m_throw_named(vm, "Error", "Server is not running");
    int fd = (int)m_as_double(fdv) - 1;
    loop_del(fd);
    close(fd);
    listener_unregister(fd);
    m_object_set(srv, hidden_key("fd"), m_number_value(0));
    m_object_set(srv, hidden_key("closing"), m_number_value(1));
    if (argc >= 1 && m_is_fn(args[0]))
        m_object_set(srv, hidden_key("closecb"), args[0]);
    /* idle connections die now; in-flight ones die with their response */
    for (int i = 0; i < sMaxConn; i++) {
        MConn* c = sConns[i];
        if (!c || !c->active || !m_is_obj(c->server)) continue;
        if (m_as_obj(c->server) != srv) continue;
        if (c->wlen - c->woff == 0 && c->headLen == 0 && c->rlen == 0)
            conn_destroy(vm, c);
        else
            c->closeAfterFlush = 1;
    }
    maybe_finish_close(vm, thisv);
    return thisv;
}

static MValue native_server_address(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "Server.prototype.address called on an incompatible receiver");
    MObject* srv = m_as_obj(thisv);
    MValue fdv = m_object_get(srv, hidden_key("fd"));
    if (!m_is_number(fdv) || m_as_double(fdv) <= 0.0)
        return M_NULL;
    MObject* o = m_object_new();
    m_object_set(o, m_ptr_value(m_string_new("address", 7)),
                 m_object_get(srv, hidden_key("host")));
    m_object_set(o, m_ptr_value(m_string_new("port", 4)),
                 m_object_get(srv, hidden_key("port")));
    m_object_set(o, m_ptr_value(m_string_new("family", 6)),
                 m_object_get(srv, hidden_key("addrfam")));
    return m_obj_value(o);
}

/* ───────────────────── native constructors (instanceof anchors) ───────────────────── */

static MValue server_make(VM* vm, int http, MValue handler, MObject* fresh) {
    (void)vm;
    MObject* srv = fresh ? fresh : m_object_new();
    srv->proto = sSrvProto;
    m_object_set(srv, hidden_key("isserver"), m_number_value(1));
    m_object_set(srv, hidden_key("http"), m_number_value(http ? 1.0 : 0.0));
    if (m_is_fn(handler))
        m_object_set(srv, hidden_key("handler"), handler);
    return m_obj_value(srv);
}

static MValue native_net_create_server(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    MValue handler = (argc >= 1 && m_is_fn(args[0])) ? args[0] : M_UNDEFINED;
    return server_make(vm, 0, handler, NULL);
}
static MValue native_http_create_server(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    MValue handler = (argc >= 1 && m_is_fn(args[0])) ? args[0] : M_UNDEFINED;
    return server_make(vm, 1, handler, NULL);
}

static MValue native_net_server_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MValue handler = (argc >= 1 && m_is_fn(args[0])) ? args[0] : M_UNDEFINED;
    if (m_is_obj(thisv))
        return server_make(vm, 0, handler, m_as_obj(thisv));
    return server_make(vm, 0, handler, NULL);
}
static MValue native_http_server_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MValue handler = (argc >= 1 && m_is_fn(args[0])) ? args[0] : M_UNDEFINED;
    if (m_is_obj(thisv))
        return server_make(vm, 1, handler, m_as_obj(thisv));
    return server_make(vm, 1, handler, NULL);
}
static MValue native_http_incoming_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc; (void)vm;
    if (m_is_obj(thisv)) return thisv;              /* OP_NEW: proto via fnprops */
    MObject* o = m_object_new();
    o->proto = sReqProto;
    return m_obj_value(o);
}
static MValue native_http_response_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc; (void)vm;
    if (m_is_obj(thisv)) return thisv;
    MObject* o = m_object_new();
    o->proto = sResProto;
    return m_obj_value(o);
}

/* https / http2 stubs — measured never-executed TLS/h2 paths (edge-proxy policy) */
static MValue native_tls_connect(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv; (void)args; (void)argc;
    m_throw_named(vm, "Error",
                  "ERR_MIKRO_UNSUPPORTED: terminate TLS at your edge proxy (e.g. cloudflared/caddy)");
}
static MValue native_tls_create_connection(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv; (void)args; (void)argc;
    m_throw_named(vm, "Error",
                  "ERR_MIKRO_UNSUPPORTED: terminate TLS at your edge proxy (e.g. cloudflared/caddy)");
}

static MValue native_child_process_spawn(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv; (void)args; (void)argc;
    m_throw_named(vm, "Error",
                  "ERR_MIKRO_UNSUPPORTED: child processes are not supported under mikro "
                  "(single-binary runtime; run services as separate mikro processes)");
}

static MValue native_https_create_server(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv; (void)args; (void)argc;
    m_throw_named(vm, "Error",
                  "ERR_MIKRO_UNSUPPORTED: terminate TLS at your edge proxy (e.g. cloudflared/caddy)");
}
static MValue native_http2_create_secure_server(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv; (void)args; (void)argc;
    m_throw_named(vm, "Error",
                  "ERR_MIKRO_UNSUPPORTED: terminate HTTP/2 at your edge proxy (e.g. cloudflared/caddy)");
}

/* ───────────────────── registry tables ───────────────────── */

static const MNativeEntry kServerMethodsNatives[] = {
    {"listen", native_server_listen},
    {"close", native_server_close},
    {"address", native_server_address},
};
static const MNativeEntry kResMethodsNatives[] = {
    {"setHeader", native_res_set_header},
    {"writeHead", native_res_write_head},
    {"write", native_res_write},
    {"end", native_res_end},
};
/* ————— the client socket natives ————— */

static MValue native_net_create_connection(VM* vm, MValue thisv,
                                          MValue* args, uint32_t argc) {
    (void)thisv;
    char hostBuf[256];
    const char* host;
    int port;
    MValue listener;
    int aho = 0;
    sock_parse_target(vm, args, argc, &host, hostBuf, sizeof hostBuf,
                      &port, &listener, &aho);
    MObject* sock = m_object_new();
    sock->proto = sSockProto;
    m_object_set(sock, hidden_key("k"), m_number_value(-1.0));
    sock_adopt(vm, sock, host, port, listener, aho);
    return m_obj_value(sock);
}

static MValue native_net_socket_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc; (void)vm;
    if (m_is_obj(thisv)) {
        /* OP_NEW: the proto rides the fnprops anchor; mark unconnected */
        m_object_set(m_as_obj(thisv), hidden_key("k"), m_number_value(-1.0));
        return thisv;
    }
    MObject* o = m_object_new();
    o->proto = sSockProto;
    m_object_set(o, hidden_key("k"), m_number_value(-1.0));
    return m_obj_value(o);
}

static MValue native_sock_connect(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MObject* sock = sock_this(vm, thisv, "connect");
    MValue kv = m_object_get(sock, hidden_key("k"));
    if (m_is_number(kv) && m_as_double(kv) >= 0.0)
        m_throw_named(vm, "Error", "Socket is already connected");
    char hostBuf[256];
    const char* host;
    int port;
    MValue listener;
    int aho = 0;
    sock_parse_target(vm, args, argc, &host, hostBuf, sizeof hostBuf,
                      &port, &listener, &aho);
    sock_adopt(vm, sock, host, port, listener, aho);
    return thisv;
}

static MValue native_sock_write(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MObject* sock = sock_this(vm, thisv, "write");
    MConn* c = sock_conn_of(vm, sock, "write");
    if (c->endQueued || c->shutdownSent)
        m_throw_named(vm, "Error", "write after end"); /* the node law's
            message; mikro throws sync where node emits the async
            ERR_STREAM_WRITE_AFTER_END event — the out-of-profile row
            (net-gate/native-refuse pins the sync shape) */
    if (argc < 1 || args[0] == M_UNDEFINED)
        m_throw_named(vm, "TypeError", "data must be a string, Buffer or TypedArray");
    if (m_is_string(args[0])) {
        MString* ms = m_as_string(args[0]);
        size_t bl = units_utf8_len(ms);
        uint8_t* p = conn_reserve(c, bl);
        put_units_utf8(p, ms);
    } else if (m_is_buffer(args[0])) {
        MBuffer* b = m_as_buffer(args[0]);
        uint32_t bn = b->data->len;
        uint8_t* p = conn_reserve(c, bn);
        for (uint32_t i = 0; i < bn; i++) p[i] = (uint8_t)b->data->units[i];
    } else if (m_is_typedarray(args[0]) || m_is_dataview(args[0]) ||
               m_is_arraybuffer(args[0])) {
        uint32_t bn = 0;
        uint8_t* bytes = m_bytes_of_ta(args[0], &bn);
        uint8_t* p = conn_reserve(c, bn);
        memcpy(p, bytes, bn);
        free(bytes);
    } else {
        m_throw_named(vm, "TypeError", "data must be a string, Buffer or TypedArray");
    }
    if (argc >= 2 && m_is_fn(args[1])) {
        if (c->writeCbCount >= 8)
            m_throw_named(vm, "Error",
                          "too many pending write callbacks (profile bound)");
        c->writeCbs[c->writeCbCount++] = args[1];
    }
    conn_flush(vm, c); /* opportunistic drain; epollout handles the rest */
    if (!c->active || c->stale) return thisv;
    return ((c->wlen - c->woff) < SOCK_HIGH_WATER) ? M_TRUE : M_FALSE;
}

static MValue native_sock_end(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MObject* sock = sock_this(vm, thisv, "end");
    MConn* c = sock_conn_of(vm, sock, "end");
    if (c->endQueued || c->shutdownSent) return thisv; /* node: 2nd end() no-ops */
    if (argc >= 1 && args[0] != M_UNDEFINED && !c->wantWrite && c->wlen == c->woff) {
        /* inline payload: queue it, then the fin rides the drain */
        if (m_is_string(args[0])) {
            MString* ms = m_as_string(args[0]);
            uint8_t* p = conn_reserve(c, units_utf8_len(ms));
            put_units_utf8(p, ms);
        } else if (m_is_buffer(args[0])) {
            MBuffer* b = m_as_buffer(args[0]);
            uint32_t bn = b->data->len;
            uint8_t* p = conn_reserve(c, bn);
            for (uint32_t i = 0; i < bn; i++) p[i] = (uint8_t)b->data->units[i];
        } else if (m_is_typedarray(args[0]) || m_is_dataview(args[0]) ||
                   m_is_arraybuffer(args[0])) {
            uint32_t bn = 0;
            uint8_t* bytes = m_bytes_of_ta(args[0], &bn);
            uint8_t* p = conn_reserve(c, bn);
            memcpy(p, bytes, bn);
            free(bytes);
        }
        if (argc >= 2 && m_is_fn(args[1])) {
            if (c->writeCbCount >= 8)
                m_throw_named(vm, "Error",
                              "too many pending write callbacks (profile bound)");
            c->writeCbs[c->writeCbCount++] = args[1];
        }
    }
    c->endQueued = 1;
    conn_flush(vm, c); /* drains; the flush arm sends the fin */
    return thisv;
}

static MValue native_sock_destroy(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    MObject* sock = sock_this(vm, thisv, "destroy");
    MValue kv = m_object_get(sock, hidden_key("k"));
    if (m_is_number(kv)) {
        double d = m_as_double(kv);
        if (d >= 0.0 && d < (double)sMaxConn) {
            MConn* c = sConns[(int)d];
            if (c && c->active && c->client) {
                int hadErr = c->hadErr;
                sock_emit_close(vm, c, hadErr);
                conn_destroy(vm, c);
            }
        }
    }
    return thisv;
}

static MValue native_sock_set_encoding(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MObject* sock = sock_this(vm, thisv, "setEncoding");
    int enc = 0;
    if (argc >= 1 && args[0] != M_UNDEFINED && args[0] != M_NULL) {
        if (!m_is_string(args[0]))
            m_throw_named(vm, "TypeError", "encoding must be a string");
        if (m_string_eq_ascii(m_as_string(args[0]), "utf8") ||
            m_string_eq_ascii(m_as_string(args[0]), "utf-8")) enc = 1;
        else {
            char eb[64];
            int eh = 0;
            const char* es = net_view(m_as_string(args[0]), eb, sizeof eb, &eh);
            m_throw_named(vm, "TypeError",
                          "Encoding must be 'utf8' (the Mikro profile ships "
                          "one): '%s' is not supported", es);
        }
    }
    m_object_set(sock, hidden_key("enc"), m_number_value((double)enc));
    MValue kv = m_object_get(sock, hidden_key("k"));
    if (m_is_number(kv)) {
        double d = m_as_double(kv);
        if (d >= 0.0 && d < (double)sMaxConn) {
            MConn* c = sConns[(int)d];
            if (c && c->active && c->client) c->encoding = enc;
        }
    }
    return M_UNDEFINED;
}

static MValue native_sock_set_nodelay(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MObject* sock = sock_this(vm, thisv, "setNoDelay");
    int noDelay = 1;
    if (argc >= 1 && args[0] == M_FALSE) noDelay = 0;
    MValue kv = m_object_get(sock, hidden_key("k"));
    if (m_is_number(kv) && m_as_double(kv) >= 0.0 && m_as_double(kv) < (double)sMaxConn) {
        MConn* c = sConns[(int)m_as_double(kv)];
        if (c && c->active && c->client)
            setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &noDelay, sizeof noDelay);
    }
    return M_UNDEFINED;
}

static MValue native_net_is_ip(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc < 1 || !m_is_string(args[0])) return m_number_value(0);
    char* s = m_str_utf8dup((MString*)m_as_ptr(args[0]));
    struct in_addr a4;
    struct in6_addr a6;
    double r = 0;
    if (inet_pton(AF_INET, s, &a4) == 1) r = 4;
    else if (inet_pton(AF_INET6, s, &a6) == 1) r = 6;
    free(s);
    return m_number_value(r);
}
static MValue native_net_is_ipv4(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc < 1 || !m_is_string(args[0])) return M_FALSE;
    char* s = m_str_utf8dup((MString*)m_as_ptr(args[0]));
    struct in_addr a4;
    int ok = inet_pton(AF_INET, s, &a4) == 1;
    free(s);
    return ok ? M_TRUE : M_FALSE;
}
static MValue native_net_is_ipv6(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc < 1 || !m_is_string(args[0])) return M_FALSE;
    char* s = m_str_utf8dup((MString*)m_as_ptr(args[0]));
    struct in6_addr a6;
    int ok = inet_pton(AF_INET6, s, &a6) == 1;
    free(s);
    return ok ? M_TRUE : M_FALSE;
}
static const MNativeEntry kNetModuleNatives[] = {
    {"createServer", native_net_create_server},
    {"Server", native_net_server_ctor},
    {"createConnection", native_net_create_connection},
    {"connect", native_net_create_connection},
    {"Socket", native_net_socket_ctor},
    {"isIP", native_net_is_ip},
    {"isIPv4", native_net_is_ipv4},
    {"isIPv6", native_net_is_ipv6},
};
static const MNativeEntry kHttpModuleNatives[] = {
    {"createServer", native_http_create_server},
    {"Server", native_http_server_ctor},
    {"IncomingMessage", native_http_incoming_ctor},
    {"ServerResponse", native_http_response_ctor},
};
static const MNativeEntry kHttpsModuleNatives[] = {
    {"createServer", native_https_create_server},
    {"createSecureServer", native_https_create_server},
};
static const MNativeEntry kHttp2ModuleNatives[] = {
    {"createServer", native_http2_create_secure_server},
    {"createSecureServer", native_http2_create_secure_server},
};

const MNativeEntry* m_server_methods_natives(uint32_t* count) {
    *count = sizeof kServerMethodsNatives / sizeof kServerMethodsNatives[0];
    return kServerMethodsNatives;
}
const MNativeEntry* m_res_methods_natives(uint32_t* count) {
    *count = sizeof kResMethodsNatives / sizeof kResMethodsNatives[0];
    return kResMethodsNatives;
}
const MNativeEntry* m_net_module_natives(uint32_t* count) {
    *count = sizeof kNetModuleNatives / sizeof kNetModuleNatives[0];
    return kNetModuleNatives;
}
static const MNativeEntry kSockMethodsNatives[] = {
    {"connect", native_sock_connect},
    {"write", native_sock_write},
    {"end", native_sock_end},
    {"destroy", native_sock_destroy},
    {"setEncoding", native_sock_set_encoding},
    {"setNoDelay", native_sock_set_nodelay},
};
const MNativeEntry* m_sock_methods_natives(uint32_t* count) {
    *count = sizeof kSockMethodsNatives / sizeof kSockMethodsNatives[0];
    return kSockMethodsNatives;
}
const MNativeEntry* m_http_module_natives(uint32_t* count) {
    *count = sizeof kHttpModuleNatives / sizeof kHttpModuleNatives[0];
    return kHttpModuleNatives;
}
static const MNativeEntry kTlsNatives[] = {
    {"connect", native_tls_connect},
    {"createConnection", native_tls_create_connection},
};
const MNativeEntry* m_tls_module_natives(uint32_t* count) {
    *count = sizeof kTlsNatives / sizeof kTlsNatives[0];
    return kTlsNatives;
}
static const MNativeEntry kChildProcessNatives[] = {
    {"spawn", native_child_process_spawn},
};
const MNativeEntry* m_child_process_module_natives(uint32_t* count) {
    *count = sizeof kChildProcessNatives / sizeof kChildProcessNatives[0];
    return kChildProcessNatives;
}
const MNativeEntry* m_https_module_natives(uint32_t* count) {
    *count = sizeof kHttpsModuleNatives / sizeof kHttpsModuleNatives[0];
    return kHttpsModuleNatives;
}
const MNativeEntry* m_http2_module_natives(uint32_t* count) {
    *count = sizeof kHttp2ModuleNatives / sizeof kHttp2ModuleNatives[0];
    return kHttp2ModuleNatives;
}

/* ───────────────────── proto construction (called once at init) ───────────────────── */

void m_net_init(VM* vm) {
    if (net_inited) return;
    net_inited = 1;
    /* the listener fd table starts at "none": static zero would make
     * listener_find(0) match a phantom fd 0 (zeroed entries) and
     * mis-dispatch stdin events to accept() */
    for (int i = 0; i < NET_MAX_LISTEN; i++) sListenerFds[i] = -1;
    sListenerCount = 0;
    m_ws_init(vm); /* the WS connection proto (chains to EventEmitter) */
    MObject* ee = m_ee_methods_proto();        /* built by modules.c first */
    sSrvProto = m_object_new();
    sSrvProto->proto = ee;
    sReqProto = m_object_new();
    sReqProto->proto = ee;
    {
        uint32_t rqn;
        const MNativeEntry* reqEnts = m_registry_table(MREG_REQ_METHODS, &rqn);
        for (uint32_t k = 0; k < rqn; k++) {
            MFn* fn = m_native_fn_at(vm, m_registry_offset(MREG_REQ_METHODS, k));
            m_native_fn_set_name(fn, reqEnts[k].name);
            m_object_set(sReqProto,
                         m_ptr_value(m_string_new(reqEnts[k].name,
                                                  (uint32_t)strlen(reqEnts[k].name))),
                         m_fn_value(fn));
        }
    }
    sResProto = m_object_new();
    sResProto->proto = ee;
    sSockProto = m_object_new();
    sSockProto->proto = ee; /* emitter rides the proto chain (on/once/…) */
    {
        uint32_t sn;
        const MNativeEntry* sent = m_registry_table(MREG_SOCK_METHODS, &sn);
        for (uint32_t k = 0; k < sn; k++) {
            MFn* fn = m_native_fn_at(vm, m_registry_offset(MREG_SOCK_METHODS, k));
            m_native_fn_set_name(fn, sent[k].name);
            m_object_set(sSockProto,
                         m_ptr_value(m_string_new(sent[k].name,
                                                  (uint32_t)strlen(sent[k].name))),
                         m_fn_value(fn));
        }
    }

    uint32_t n;
    const MNativeEntry* ents = m_registry_table(MREG_SERVER_METHODS, &n);
    for (uint32_t k = 0; k < n; k++) {
        MFn* fn = m_native_fn_at(vm, m_registry_offset(MREG_SERVER_METHODS, k));
        m_native_fn_set_name(fn, ents[k].name);
        m_object_set(sSrvProto, m_ptr_value(m_string_new(ents[k].name,
                                                          (uint32_t)strlen(ents[k].name))),
                     m_fn_value(fn));
    }
    ents = m_registry_table(MREG_RES_METHODS, &n);
    for (uint32_t k = 0; k < n; k++) {
        MFn* fn = m_native_fn_at(vm, m_registry_offset(MREG_RES_METHODS, k));
        m_native_fn_set_name(fn, ents[k].name);
        m_object_set(sResProto, m_ptr_value(m_string_new(ents[k].name,
                                                          (uint32_t)strlen(ents[k].name))),
                     m_fn_value(fn));
    }

    /* fnprops for the four constructors (instanceof anchors) */
    static const struct { int reg; uint32_t off; MObject** proto; const char* name; } kCtors[] = {
        {MREG_NET_MODULE, 1, &sSrvProto, "Server"},
        {MREG_NET_MODULE, 4, &sSockProto, "Socket"},
        {MREG_HTTP_MODULE, 1, &sSrvProto, "Server"},
        {MREG_HTTP_MODULE, 2, &sReqProto, "IncomingMessage"},
        {MREG_HTTP_MODULE, 3, &sResProto, "ServerResponse"},
    };
    for (size_t i = 0; i < sizeof kCtors / sizeof kCtors[0]; i++) {
        MFn* fn = m_native_fn_at(vm, m_registry_offset(kCtors[i].reg, kCtors[i].off));
        m_native_fn_set_name(fn, kCtors[i].name);
        FnProp* p = m_fnprops_attach(vm, fn);
        p->proto = *kCtors[i].proto;
        /* node's surface: every HTTP/net constructor carries an own
         * .prototype data record (non-writable, non-enumerable,
         * non-configurable) — the intrinsic mint's exact shape; without
         * it `res instanceof http.ServerResponse` cannot answer */
        if (!p->props) p->props = m_object_new();
        m_object_set(p->props,
                     m_ptr_value(m_string_new("prototype", 9)),
                     m_obj_value(*kCtors[i].proto));
        m_object_set_attrs(p->props,
                           m_ptr_value(m_string_new("prototype", 9)), 0);
    }
}


/* — GC integration: connection-held MValues and the C-cached request/
 * response/server protos are roots while the conns live — */
static void roots_net(void) {
    for (int i = 0; i < sMaxConn; i++) {
        MConn* c = sConns[i];
        if (!c) continue;
        gc_mark_v(c->server);
        gc_mark_v(c->headerKvs);
        gc_mark_v(c->socketV);
        for (int k = 0; k < c->writeCbCount && k < 8; k++)
            gc_mark_v(c->writeCbs[k]);
        if (c->liveRes != M_UNDEFINED) gc_mark_v(c->liveRes);
        if (c->resAnchor != M_UNDEFINED) gc_mark_v(c->resAnchor);
    }
    for (int i = 0; i < NET_MAX_CONN_LIMIT; i++) {
        MValue g = sDispatchGhosts[i];
        if (g != 0) gc_mark_v(g);
    }
    for (int i = 0; i < NET_MAX_LISTEN; i++) gc_mark_v(sListenerServer[i]);
    for (int t = 0; t < 2; t++)
        for (int i = 0; i < sKeyCount[t]; i++) gc_mark_v(sKeyCache[t][i]);
    if (sSrvProto) gc_mark_any(sSrvProto);
    if (sReqProto) gc_mark_any(sReqProto);
    if (sResProto) gc_mark_any(sResProto);
    if (sSockProto) gc_mark_any(sSockProto);
}

void net_gc_boot(void) { gc_add_roots(roots_net); }
