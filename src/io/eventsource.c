/*
 * EventSource — the SSE consumer . node 26.15.0's
 * `--experimental-eventsource` semantics, minus EventTarget.
 *
 * One C tier; the substrate's fourth fd→consumer (server accept, live
 * sockets, fetch bodies, now this). Everything is nonblocking and
 * loop-driven: the constructor allocates the instance, starts a
 * nonblocking connect immediately (node dials on construction), and
 * returns with readyState 0. The whole lifecycle — connect, head
 * exchange, streaming, failure, reconnect — runs off the loop's fd
 * dispatch and the JS timer wheel.
 *
 * The laws (pinned against node's undici-es,
 * recorded in ):
 *
 * - ctor dial: numeric IPv4 / localhost only (fetch's law), https
 * via the MIKRO_HTTPS_MAP forwarder lane (law); every
 * config refusal is a synchronous throw; connection failures are
 * the error event + reconnect, never a throw.
 * - head verdict: 200 + content-type text/event-stream (case-in-
 * sensitive, parameters tolerated) → open; anything else fails the
 * connection (error event, readyState 2 closed, no reconnect).
 * - body: EOF-framed endless stream. Multi-line `data:` joins with
 * \n; `event:` names the dispatch (default `message`); `id:` sets
 * the lastEventId buffer (verbatim, empty ignored, capped);
 * `retry:` all-ASCII-digits sets the reconnection time (else
 * ignored, last good value persists), clamped to 2^31-1 ms;
 * `: ` comments and unknown fields are ignored; blank line frames
 * the dispatch; CRLF tolerated. EOF/transport error mid-stream →
 * error event, readyState 0, reconnect after the current retry
 * delay — forever, until close(). A 404/non-event-stream head
 * never reconnects. A frame with no `data:` line dispatches
 * nothing (retry/event/id still apply). An empty `data:` line
 * dispatches a message with data === "".
 * - on reconnect: GET re-dials with `Last-Event-id: <id>` when an
 * `id:` line was ever seen (first connect sends none). Retry and
 * lastEventId persist across reconnects.
 * - dispatch: plain event objects { type, data?, lastEventId } —
 * error events carry { type: "error" } only (node's law); no
 * Event classes (deviation); `this` inside handlers is the source
 * (node's law); handler errors propagate as uncaught exceptions
 * (node's default).
 * - close(): drops the fd, cancels the pending reconnect (via a
 * generation counter — the armed timer no-ops), readyState 2,
 * nothing further dispatches.
 *
 * Caps: ES_MAX simultaneous sources (16, loud RangeError at the cap),
 * ES_LINE_MAX per inbound line/frame accumulation (64 KiB — a frame
 * that never terminates fails the connection closed rather than growing
 * forever; browsers buffer unboundedly — deviation), id buffer 4 KiB,
 * head 256 KiB. The reconnect timer is the JS timer wheel (a 0-ms
 * tick delivers node's t=0 error event on an immediately
 * refused connect; a tick redials).
 */
#include "eventsource.h"
#include "httpsmap.h"
#include "loop.h"
#include "url.h"
#include "object.h"
#include "gc.h"
#include "vm.h"
#include "value.h"
#include "host.h"
#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define ES_MAX 16
#define ES_LINE_MAX (64 * 1024)
#define ES_ID_MAX 4096
#define ES_EVENT_MAX 256
#define ES_HEADER_MAX (256 * 1024)

typedef enum { ST_CONNECTING = 0, ST_HEAD = 1, ST_OPEN = 2, ST_CLOSED = 3 } ESState;

#define FRM_CL 0
#define FRM_CHUNKED 1
#define FRM_EOF 2
#define ES_RAW_MAX (8 * 1024 * 1024)   /* wire buffer bound (loud)     */

typedef struct {
    int active;
    ESState state;
    int fd;                 /* -1 when no transport is attached    */
    MValue root;            /* m_obj_value(source) — GC root       */
    MObject* source;
    uint8_t rs;             /* 0 connecting, 1 open, 2 closed      */
    uint32_t generation;    /* close() bumps — armed ticks no-op   */
    double retryMs;         /* the current reconnection time       */
    char* idBuf; size_t idLen;                    /* lastEventId   */
    uint8_t* acc; size_t accLen, accCap;          /* inbound bytes */
    char dialTarget[4098];  /* request path + query (path+'?'+query worst case) */
    char dialHostVal[312];  /* Host header (lane: original authority) */
    char dialAddr[64];      /* the resolved IPv4 string            */
    uint16_t dialPort;      /* the port to redial                  */
    int framing;            /* FRM_CL / FRM_CHUNKED / FRM_EOF      */
    size_t clRemaining;     /* FRM_CL: bytes left in the body      */
    uint8_t* rawBuf; size_t rawLen, rawCap;  /* the wire accumulator */
    int chPhase;            /* FRM_CHUNKED: 0 size, 1 data, 2 crlf */
    size_t chRemain;        /* FRM_CHUNKED: bytes left in the chunk */
    /* the frame under construction */
    char* frameEv; size_t frameEvLen;             /* null = unset  */
    uint8_t* frameData; size_t frameDataLen, frameDataCap;
    uint32_t frameDataLines;
    char* frameId; size_t frameIdLen;             /* null = unset  */
} ESConn;

static ESConn sSrcs[ES_MAX];
static MValue sTickFn = M_UNDEFINED; /* native hidden tick, set at boot */

static MValue value_key(const char* s) {
    return m_ptr_value(m_string_new(s, (uint32_t)strlen(s)));
}
static MString* ascii(const char* s) { return m_string_new(s, (uint32_t)strlen(s)); }

static void es_set_num_prop(MValue obj, const char* key, double v) {
    m_object_set(m_as_obj(obj), value_key(key), m_number_value(v));
}
static void es_set_str_prop(MValue obj, const char* key, const char* v, size_t n) {
    m_object_set(m_as_obj(obj), value_key(key),
                 m_ptr_value(m_string_new(v, (uint32_t)n)));
}

static ESConn* es_slot_by_source(MObject* source) {
    for (int i = 0; i < ES_MAX; i++)
        if (sSrcs[i].active && sSrcs[i].source == source) return &sSrcs[i];
    return NULL;
}
static ESConn* es_slot_by_fd(int fd) {
    for (int i = 0; i < ES_MAX; i++)
        if (sSrcs[i].active && sSrcs[i].fd == fd) return &sSrcs[i];
    return NULL;
}
static ESConn* es_slot_alloc(void) {
    for (int i = 0; i < ES_MAX; i++)
        if (!sSrcs[i].active) { memset(&sSrcs[i], 0, sizeof sSrcs[i]); return &sSrcs[i]; }
    return NULL;
}
static void es_slot_free_buffers(ESConn* c) {
    free(c->acc); c->acc = NULL; c->accLen = c->accCap = 0;
    free(c->rawBuf); c->rawBuf = NULL; c->rawLen = c->rawCap = 0;
    c->framing = FRM_EOF; c->clRemaining = 0; c->chPhase = 0; c->chRemain = 0;
    free(c->idBuf); c->idBuf = NULL; c->idLen = 0;
    free(c->frameEv); c->frameEv = NULL; c->frameEvLen = 0;
    free(c->frameData); c->frameData = NULL; c->frameDataLen = c->frameDataCap = 0;
    free(c->frameId); c->frameId = NULL; c->frameIdLen = 0;
    c->frameDataLines = 0;
}

/* GC roots: active slots keep their source alive */
static void roots_es(void) {
    for (int i = 0; i < ES_MAX; i++)
        if (sSrcs[i].active && sSrcs[i].root != M_UNDEFINED) gc_mark_v(sSrcs[i].root);
}
void m_eventsource_gc_boot(void) { gc_add_roots(roots_es); }

/* called once by the vm boot (EventSource wiring): hands the merged
 * index of the hidden tick native to this module */
void m_eventsource_set_tick_value(MValue tickFn) { sTickFn = tickFn; }

/* ───────────────────────── dispatch ────────────────────────────── */

static MObject* es_map(VM* vm, MValue thisv, int create) {
    (void)vm;
    MObject* self = m_as_obj(thisv);
    MValue v = m_object_get(self, m_ptr_value(ascii("\x01L")));
    if (m_is_obj(v)) return m_as_obj(v);
    if (!create) return NULL;
    MObject* map = m_object_new();
    m_object_set(self, m_ptr_value(ascii("\x01L")), m_obj_value(map));
    return map;
}

static MValue es_event_object(const char* type, const uint8_t* data,
                              size_t dataLen, int hasData, const char* lastId) {
    MObject* ev = m_object_new();
    m_object_set(ev, value_key("type"), m_ptr_value(ascii(type)));
    if (strcmp(type, "error") != 0) {
        if (hasData)
            m_object_set(ev, value_key("data"),
                         m_ptr_value(m_string_new((const char*)data, (uint32_t)dataLen)));
        m_object_set(ev, value_key("lastEventId"),
                     m_ptr_value(ascii(lastId ? lastId : "")));
    }
    return m_obj_value(ev);
}

static void es_dispatch(VM* vm, ESConn* c, const char* type,
                        const uint8_t* data, size_t dataLen, int hasData) {
    if (!c->active || c->state == ST_CLOSED) return; /* close() mid-dispatch */
    MValue source = c->root;
    const char* lid = c->idBuf ? c->idBuf : "";
    MValue ev = es_event_object(type, data, dataLen, hasData, lid);
    char handler[64];
    if (strcmp(type, "open") == 0) strcpy(handler, "onopen");
    else if (strcmp(type, "message") == 0) strcpy(handler, "onmessage");
    else if (strcmp(type, "error") == 0) strcpy(handler, "onerror");
    else handler[0] = '\0';
    if (handler[0]) {
        MValue fn = m_object_get(m_as_obj(source), value_key(handler));
        if (m_is_fn(fn)) m_call_value(vm, fn, source, &ev, 1);
    }
    MObject* map = es_map(vm, source, 0);
    if (map) {
        MValue lv = m_object_get(map, value_key(type));
        if (m_is_arr(lv)) {
            MArray* list = m_as_arr(lv);
            uint32_t n = list->len;
            for (uint32_t i = 0; i < n; i++) {
                MValue fn = list->items[i];
                if (m_is_fn(fn)) m_call_value(vm, fn, source, &ev, 1);
            }
        }
    }
}

static void es_set_rs(ESConn* c, uint8_t rs) {
    c->rs = rs;
    es_set_num_prop(c->root, "readyState", (double)rs);
}

/* frame boundary: the id buffer applies whether or not a dispatch */
static void es_frame_flush(VM* vm, ESConn* c) {
    if (c->frameId) {
        free(c->idBuf);
        c->idBuf = c->frameId; c->idLen = c->frameIdLen;
        c->frameId = NULL; c->frameIdLen = 0;
        es_set_str_prop(c->root, "lastEventId", c->idBuf, c->idLen);
    }
    if (c->frameDataLines > 0) {
        const char* type = c->frameEv ? c->frameEv : "message";
        es_dispatch(vm, c, type, c->frameData, c->frameDataLen, 1);
    }
    /* no data: line → no dispatch (node's law); retry already applied */
    free(c->frameEv); c->frameEv = NULL; c->frameEvLen = 0;
    free(c->frameData); c->frameData = NULL; c->frameDataLen = c->frameDataCap = 0;
    c->frameDataLines = 0;
}

static int frame_data_append(ESConn* c, const char* line, size_t n) {
    size_t need = c->frameDataLen + n + 1;
    if (need > ES_LINE_MAX) return -1;
    if (c->frameDataCap < need) {
        size_t cap = c->frameDataCap ? c->frameDataCap * 2 : 256;
        while (cap < need) cap *= 2;
        uint8_t* nb = realloc(c->frameData, cap);
        if (!nb) return -1;
        c->frameData = nb; c->frameDataCap = cap;
    }
    if (c->frameDataLines > 0) c->frameData[c->frameDataLen++] = '\n';
    memcpy(c->frameData + c->frameDataLen, line, n);
    c->frameDataLen += n;
    c->frameDataLines++;
    return 0;
}
static int frame_ev_set(ESConn* c, const char* line, size_t n) {
    if (n > ES_EVENT_MAX) n = ES_EVENT_MAX;
    free(c->frameEv);
    c->frameEv = malloc(n + 1);
    if (!c->frameEv) return -1;
    memcpy(c->frameEv, line, n); c->frameEv[n] = '\0'; c->frameEvLen = n;
    return 0;
}
static void frame_id_set(ESConn* c, const char* line, size_t n) {
    if (n > ES_ID_MAX) return; /* over-cap ids ignored — documented */
    free(c->frameId);
    c->frameId = malloc(n + 1);
    if (!c->frameId) return;
    memcpy(c->frameId, line, n); c->frameId[n] = '\0'; c->frameIdLen = n;
}
static void frame_retry_digits(ESConn* c, const char* line, size_t n) {
    if (n == 0) return;
    double v = 0;
    for (size_t i = 0; i < n; i++) {
        char ch = line[i];
        if (ch < '0' || ch > '9') return; /* not all digits → ignored */
        v = v * 10.0 + (double)(ch - '0');
        if (v > 2147483647.0) v = 2147483647.0;
    }
    c->retryMs = v;
}

static void es_fail_hard(VM* vm, ESConn* c);
static void es_fail_soft(VM* vm, ESConn* c);
static int es_send_head(ESConn* c, int fd);
static int es_content_type_ok(const char* ct);
static int es_head_complete(void* hdr, size_t hdrLen, int* outCode,
                            char ct[512], int* outFraming, size_t* outCl) {
    const char* s = (const char*)hdr;
    const char* eol = NULL;
    for (size_t i = 0; i + 1 < hdrLen; i++)
        if (s[i] == '\r' && s[i + 1] == '\n') { eol = s + i; break; }
    if (!eol) return -1;
    const char* p = s;
    while (p < eol && *p != ' ') p++;
    if (p < eol) p++;
    int code = 0;
    while (p < eol && *p >= '0' && *p <= '9') { code = code * 10 + (*p - '0'); p++; }
    *outCode = code;
    ct[0] = '\0';
    int framing = FRM_EOF;
    size_t clLen = 0;
    const char* line = eol + 2;
    const char* end = s + hdrLen;
    while (line + 2 <= end) {
        const char* le = NULL;
        for (const char* q = line; q + 1 < end; q++)
            if (q[0] == '\r' && q[1] == '\n') { le = q; break; }
        if (!le || le == line) break;
        size_t llen = (size_t)(le - line);
        const char* colon = memchr(line, ':', llen);
        if (colon) {
            size_t klen = (size_t)(colon - line);
            const char* v = colon + 1;
            while (v < le && (*v == ' ' || *v == '\t')) v++;
            size_t vlen = (size_t)(le - v);
            if (klen == 12 && strncasecmp(line, "content-type", 12) == 0) {
                if (vlen >= 512) vlen = 511; /* sizeof ct == 8 here (param decay) — never trust it */
                memcpy(ct, v, vlen); ct[vlen] = '\0';
            } else if (klen == 17 && strncasecmp(line, "transfer-encoding", 17) == 0) {
                /* chunked wins over content-length (HTTP law) */
                for (size_t i = 0; i + 6 < vlen; i++)
                    if (strncasecmp(v + i, "chunked", 7) == 0) { framing = FRM_CHUNKED; break; }
            } else if (klen == 14 && strncasecmp(line, "content-length", 14) == 0) {
                if (framing == FRM_EOF) {
                    for (size_t i = 0; i < vlen; i++)
                        if (v[i] < '0' || v[i] > '9') return -1;   /* malformed CL — loud */
                    unsigned long long n = 0;
                    for (size_t i = 0; i < vlen; i++) {
                        n = n * 10 + (unsigned long long)(v[i] - '0');
                        if (n > (unsigned long long)SIZE_MAX) return -1;
                    }
                    framing = FRM_CL;
                    clLen = (size_t)n;
                }
            }
        }
        line = le + 2;
    }
    *outFraming = framing;
    *outCl = clLen;
    return 0;
}

static void es_line(VM* vm, ESConn* c, const char* line, size_t n) {
    if (n == 0) { es_frame_flush(vm, c); return; }
    if (line[0] == ':') return; /* comment — ignored */
    size_t colon = 0;
    while (colon < n && line[colon] != ':') colon++;
    const char* field; size_t flen;
    const char* value = ""; size_t vlen = 0;
    if (colon < n) {
        field = line; flen = colon;
        value = line + colon + 1; vlen = n - colon - 1;
        if (vlen > 0 && value[0] == ' ') { value++; vlen--; }
    } else {
        field = line; flen = n;
    }
    if (flen == 4 && memcmp(field, "data", 4) == 0) {
        if (frame_data_append(c, value, vlen) != 0)
            es_fail_hard(vm, c); /* ES_LINE_MAX breach: loud closed */
    }
    else if (flen == 5 && memcmp(field, "event", 5) == 0) frame_ev_set(c, value, vlen);
    else if (flen == 2 && memcmp(field, "id", 2) == 0) {
        if (vlen > 0) frame_id_set(c, value, vlen);   /* empty id ignored */
    }
    else if (flen == 5 && memcmp(field, "retry", 5) == 0) frame_retry_digits(c, value, vlen);
    /* unknown fields ignored */
}

static int es_drain_lines(VM* vm, ESConn* c) {
    size_t start = 0;
    for (;;) {
        if (c->state == ST_CLOSED) return 0;
        size_t nl = start;
        while (nl < c->accLen && c->acc[nl] != '\n') nl++;
        if (nl >= c->accLen) break;
        size_t len = nl - start;
        const char* line = (const char*)c->acc + start;
        size_t clean = len;
        if (clean > 0 && line[clean - 1] == '\r') clean--;
        es_line(vm, c, line, clean);
        start = nl + 1;
    }
    if (start > 0) {
        memmove(c->acc, c->acc + start, c->accLen - start);
        c->accLen -= start;
    }
    return 0;
}

static int es_acc_push(ESConn* c, const uint8_t* p, size_t n) {
    if (c->accLen + n > ES_LINE_MAX) return -1;
    if (c->accCap < c->accLen + n) {
        size_t cap = c->accCap ? c->accCap * 2 : 4096;
        while (cap < c->accLen + n) cap *= 2;
        uint8_t* nb = realloc(c->acc, cap);
        if (!nb) return -1;
        c->acc = nb; c->accCap = cap;
    }
    memcpy(c->acc + c->accLen, p, n);
    c->accLen += n;
    return 0;
}

/* ───────────────────── transport lifecycle ─────────────────────── */

static void es_teardown_fd(ESConn* c) {
    if (c->fd >= 0) { loop_del(c->fd); close(c->fd); }
    c->fd = -1;
}

/* arm the JS timer for the reconnect; fires the t=0 error
 * event (immediately-refused connect), redials */
static void es_arm_tick(VM* vm, ESConn* c, double delay, double phase) {
    int gi = host_global_index("setTimeout");
    if (gi < 0 || sTickFn == M_UNDEFINED) return;
    MValue st = m_vm_global_at(vm, gi);
    if (!m_is_fn(st)) return;
    MValue args[5] = { sTickFn, m_number_value(delay), c->root,
                       m_number_value((double)c->generation),
                       m_number_value(phase) };
    m_call_value(vm, st, M_UNDEFINED, args, 5);
}

static void es_fail_soft(VM* vm, ESConn* c) {
    es_teardown_fd(c);
    c->rawLen = 0;                        /* the pipe is dead — its tail bytes are discarded */
    es_set_rs(c, 0);                      /* readyState 0 — connecting */
    es_dispatch(vm, c, "error", NULL, 0, 0);
    c->state = ST_CLOSED;                 /* after the dispatch — close() mid-handler is fine */
    c->generation++;
    es_arm_tick(vm, c, c->retryMs, 1);    /* redial after retryMs      */
}
static void es_fail_hard(VM* vm, ESConn* c) {
    es_teardown_fd(c);
    c->rawLen = 0;
    es_set_rs(c, 2);                      /* closed — no reconnect      */
    es_dispatch(vm, c, "error", NULL, 0, 0);
    c->state = ST_CLOSED;                 /* after the dispatch */
    c->generation++;
}

/* ───────────── framing: the wire → payload pipeline ────────────── */

static int es_raw_push(ESConn* c, const uint8_t* p, size_t n) {
    if (c->rawLen + n > ES_RAW_MAX) return -1;
    if (c->rawCap < c->rawLen + n) {
        size_t cap = c->rawCap ? c->rawCap * 2 : 4096;
        while (cap < c->rawLen + n) cap *= 2;
        uint8_t* nb = realloc(c->rawBuf, cap);
        if (!nb) return -1;
        c->rawBuf = nb; c->rawCap = cap;
    }
    memcpy(c->rawBuf + c->rawLen, p, n);
    c->rawLen += n;
    return 0;
}

static void es_raw_consume(ESConn* c, size_t n) {
    memmove(c->rawBuf, c->rawBuf + n, c->rawLen - n);
    c->rawLen -= n;
}

/* feed wire bytes through the response framing; payload bytes go to
 * the line accumulator; end-of-stream → fail_soft (error + reconnect) */
static int es_inbound(VM* vm, ESConn* c) {
    if (c->framing == FRM_EOF) {
        if (c->rawLen > 0) {
            if (es_acc_push(c, c->rawBuf, c->rawLen) != 0) return -1;
            c->rawLen = 0;
        }
        es_drain_lines(vm, c);
        return 0;
    }
    if (c->framing == FRM_CL) {
        if (c->rawLen == 0) return 0;
        size_t take = c->rawLen < c->clRemaining ? c->rawLen : c->clRemaining;
        if (take > 0) {
            if (es_acc_push(c, c->rawBuf, take) != 0) return -1;
            es_raw_consume(c, take);
            c->clRemaining -= take;
        }
        es_drain_lines(vm, c);
        if (c->state == ST_CLOSED) return 0;
        if (c->clRemaining == 0) { c->rawLen = 0; es_fail_soft(vm, c); }  /* complete */
        return 0;
    }
    /* FRM_CHUNKED */
    for (;;) {
        if (c->state == ST_CLOSED) return 0;
        if (c->chPhase == 0) {
            size_t lineEnd = SIZE_MAX, pos = 0;
            for (size_t i = 0; i + 1 < c->rawLen; i++)
                if (c->rawBuf[i] == '\r' && c->rawBuf[i + 1] == '\n') { lineEnd = i; pos = i + 2; break; }
            if (lineEnd == SIZE_MAX) {
                if (c->rawLen > ES_HEADER_MAX) return -1;
                return 0;
            }
            size_t semi = 0;
            while (semi < lineEnd && c->rawBuf[semi] != ';') semi++;
            uint32_t size = 0;
            for (size_t i = 0; i < semi; i++) {
                char ch = (char)c->rawBuf[i];
                int digit = ch >= '0' && ch <= '9' ? ch - '0'
                          : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10
                          : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
                if (digit < 0) return -1;
                size = size * 16 + (uint32_t)digit;
            }
            es_raw_consume(c, pos);
            if (size == 0) {
                /* terminal chunk — the trailing CRLF (if any) is the
                 * frame terminator; all residual wire bytes belong to
                 * a pipelined sibling we are closing. Drop them. */
                c->rawLen = 0;
                c->chPhase = 0; c->chRemain = 0;
                es_fail_soft(vm, c);
                return 0;
            }
            c->chRemain = size;
            c->chPhase = 1;
        } else if (c->chPhase == 1) {
            if (c->rawLen == 0) return 0;
            size_t take = c->rawLen < c->chRemain ? c->rawLen : c->chRemain;
            if (es_acc_push(c, c->rawBuf, take) != 0) return -1;
            es_raw_consume(c, take);
            c->chRemain -= take;
            es_drain_lines(vm, c);
            if (c->state == ST_CLOSED) return 0;
            if (c->chRemain == 0) c->chPhase = 2;
        } else { /* chPhase 2: CRLF after the chunk data */
            if (c->rawLen < 2) return 0;
            if (c->rawBuf[0] == '\r' && c->rawBuf[1] == '\n') {
                es_raw_consume(c, 2);
                c->chPhase = 0;
            } else {
                return -1;
            }
        }
    }
}

/* ───────────── the fd dispatch — the substrate's 4th leg ───────── */

static int es_send_head(ESConn* c, int fd) {
    char head[8192];
    int hn = snprintf(head, sizeof head,
                      "GET %s HTTP/1.1\r\nHost: %s\r\n"
                      "Accept: text/event-stream\r\n"
                      "Connection: keep-alive\r\n"
                      "User-Agent: mikro/0.1 (eventsource)\r\n",
                      c->dialTarget, c->dialHostVal);
    if (c->idBuf && c->idLen > 0) {
        hn += snprintf(head + hn, sizeof head - (size_t)hn, "Last-Event-ID: ");
        for (size_t i = 0; i < c->idLen && hn < (int)sizeof head - 3; i++) {
            char ch = c->idBuf[i];
            if ((unsigned char)ch < 0x20 || ch == 0x7f) continue; /* header-unsafe */
            head[hn++] = ch;
        }
        hn += snprintf(head + hn, sizeof head - (size_t)hn, "\r\n");
    }
    hn += snprintf(head + hn, sizeof head - (size_t)hn, "\r\n");
    if (hn <= 0 || (size_t)hn >= sizeof head) return -1;
    ssize_t sent = send(fd, head, (size_t)hn, 0);
    return sent == (ssize_t)hn ? 0 : -1;
}

void m_eventsource_ready(VM* vm, int fd, int revents) {
    ESConn* c = es_slot_by_fd(fd);
    if (!c) return;
    if (c->state == ST_CONNECTING) {
        if (revents & MIKRO_POLL_WRITE) {
            int soerr = 0;
            socklen_t sl = sizeof soerr;
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) != 0 || soerr != 0) {
                es_fail_soft(vm, c);      /* connect failure: error + reconnect */
                return;
            }
            if (es_send_head(c, fd) != 0) { es_fail_soft(vm, c); return; }
            c->state = ST_HEAD;
            loop_mod(fd, MIKRO_POLL_READ);
            return;
        }
        es_fail_soft(vm, c);
        return;
    }
    /* ST_HEAD / ST_OPEN: inbound bytes */
    uint8_t buf[8192];
    ssize_t got = recv(fd, buf, sizeof buf, 0);
    if (got == 0) { es_fail_soft(vm, c); return; }        /* EOF: error + reconnect */
    if (got < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        es_fail_soft(vm, c);
        return;
    }
    if (es_raw_push(c, buf, (size_t)got) != 0) { es_fail_hard(vm, c); return; }
    if (c->state == ST_HEAD) {
        size_t sep = SIZE_MAX;
        for (size_t i = 0; i + 3 < c->rawLen; i++)
            if (c->rawBuf[i] == '\r' && c->rawBuf[i + 1] == '\n' &&
                c->rawBuf[i + 2] == '\r' && c->rawBuf[i + 3] == '\n') { sep = i + 4; break; }
        if (sep == SIZE_MAX) {
            if (c->rawLen > ES_HEADER_MAX) es_fail_hard(vm, c);
            return;
        }
        int code = 0;
        char ct[512];
        int framing = FRM_EOF;
        size_t clLen = 0;
        int hc = es_head_complete(c->rawBuf, sep, &code, ct, &framing, &clLen);
        if (hc != 0 || code != 200 || !es_content_type_ok(ct)) {
            es_fail_hard(vm, c);          /* 404/non-event-stream: closed */
            return;
        }
        es_raw_consume(c, sep);
        c->framing = framing;
        c->clRemaining = clLen;
        c->chPhase = 0; c->chRemain = 0;
        c->state = ST_OPEN;
        es_set_rs(c, 1);
        es_dispatch(vm, c, "open", NULL, 0, 0);
        if (c->state == ST_CLOSED) return;   /* a handler closed() on open */
    }
    if (es_inbound(vm, c) != 0) es_fail_hard(vm, c);
}


static int es_content_type_ok(const char* ct) {
    while (*ct == ' ') ct++;
    return strncasecmp(ct, "text/event-stream", 17) == 0;
}

/* ───────────── the constructor ──────────────────────────────────── */

static MValue native_eventsource_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError",
            "EventSource constructor cannot be invoked without 'new'");
    if (argc < 1 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "EventSource requires a URL string");
    MString* urlM = (MString*)m_as_ptr(args[0]);
    char* url = m_str_utf8dup(urlM);
    UrlParts p;
    if (m_url_parse_absolute(url, strlen(url), &p) != 0) {
        free(url);
        m_throw_named(vm, "TypeError", "EventSource: invalid URL");
    }
    /* { withCredentials: true } is refused loudly — mikro has no
     * credential storage; TLS terminates at the edge */
    if (argc >= 2 && m_is_obj(args[1])) {
        MValue wc = m_object_get(m_as_obj(args[1]), value_key("withCredentials"));
        if (wc != M_UNDEFINED && m_to_number_value(vm, wc) != 0) {
            free(url);
            m_throw_named(vm, "TypeError",
                "EventSource: withCredentials is not supported in the Mikro profile "
                "(no credential storage; TLS terminates at the edge)");
        }
    }
    char hostHeader[312]; hostHeader[0] = '\0';
    if (strcmp(p.scheme, "http") != 0) {
        if (strcmp(p.scheme, "https") == 0) {
            char laneErr[1024];
            if (lane_apply(&p, hostHeader, laneErr) < 0) {
                free(url);
                m_throw_named(vm, "TypeError", laneErr);
            }
        } else {
            free(url);
            m_throw_named(vm, "TypeError",
                "EventSource: only http:// and https:// URLs are supported in the Mikro profile");
        }
    }
    /* the dial law: numeric IPv4 / localhost — names belong to the edge */
    const char* host = strcmp(p.hostname, "localhost") == 0 ? "127.0.0.1" : p.hostname;
    struct in_addr addr;
    if (inet_pton(AF_INET, host, &addr) != 1) {
        char msg[400]; /* literal (~110) + hostname (≤255) + NUL */
        snprintf(msg, sizeof msg,
                 "EventSource: hostname '%s' requires DNS - the edge tier owns name resolution (numeric IPs or localhost only)",
                 p.hostname);
        free(url);
        m_throw_named(vm, "TypeError", msg);
    }
    uint16_t port = 80;
    if (p.port[0]) {
        char* end = NULL;
        long v = strtol(p.port, &end, 10);
        if (!end || *end != '\0' || v < 1 || v > 65535) {
            free(url);
            m_throw_named(vm, "TypeError", "EventSource: invalid port");
        }
        port = (uint16_t)v;
    }
    ESConn* slot = es_slot_alloc();
    if (!slot) {
        free(url);
        m_throw_named(vm, "RangeError", "EventSource: too many live EventSource instances (16)");
    }
    /* request target: path (default /) + raw query */
    const char* pathPart = p.path[0] ? p.path : "/";
    if (p.query[0])
        snprintf(slot->dialTarget, sizeof slot->dialTarget, "%s?%s", pathPart, p.query);
    else
        snprintf(slot->dialTarget, sizeof slot->dialTarget, "%s", pathPart);
    if (hostHeader[0]) snprintf(slot->dialHostVal, sizeof slot->dialHostVal, "%s", hostHeader);
    else if (p.port[0] && strcmp(p.port, "80") != 0)
        snprintf(slot->dialHostVal, sizeof slot->dialHostVal, "%s:%s", p.hostname, p.port);
    else
        snprintf(slot->dialHostVal, sizeof slot->dialHostVal, "%s", p.hostname);
    snprintf(slot->dialAddr, sizeof slot->dialAddr, "%.15s", host); /* IPv4 dotted-quad ≤ 15 */
    slot->dialPort = port;
    /* the instance object — the engine's fresh `new` object (its proto
     * is already EventSource.prototype); readyState/url/withCredentials/
     * lastEventId are own data props (deviation: node has accessors) */
    MObject* inst = m_as_obj(thisv);
    slot->active = 1;
    slot->state = ST_CONNECTING;
    slot->fd = -1;
    slot->rs = 0;
    slot->retryMs = 3000;
    slot->generation = 1;
    slot->source = inst;
    slot->root = thisv;
    es_set_num_prop(slot->root, "readyState", 0);
    es_set_str_prop(slot->root, "url", url, strlen(url));
    m_object_set(inst, value_key("withCredentials"), M_FALSE);
    es_set_str_prop(slot->root, "lastEventId", "", 0);
    m_object_set(inst, value_key("onopen"), M_NULL);
    m_object_set(inst, value_key("onmessage"), M_NULL);
    m_object_set(inst, value_key("onerror"), M_NULL);
    /* the hidden identity marker: every method receiver check reads it */
    m_object_set(inst, m_ptr_value(ascii("\x01" "ES")), m_number_value(1));
    free(url);
    /* start the nonblocking dial immediately — node dials on ctor */
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int started = 0;
    if (fd >= 0) {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET;
        sa.sin_port = htons(port);
        sa.sin_addr = addr;
        int cr = connect(fd, (struct sockaddr*)&sa, sizeof sa);
        if (cr == 0 || errno == EINPROGRESS) {
            slot->fd = fd;
            slot->state = ST_CONNECTING;
            int la = loop_add(fd, MIKRO_POLL_WRITE);
            (void)la;
            started = 1;
        } else {
            close(fd);
        }
    }
    if (!started) {
        /* the immediately-refused connect: the error event fires on the
         * next loop pass (0ms tick), not inside this ctor —
         * handlers attach before then, node's t=0 law */
        slot->state = ST_CLOSED;
        slot->fd = -1;
        es_arm_tick(vm, slot, 0, 0);
    }
    return slot->root;
}

static int es_is_source(VM* vm, MValue thisv) {
    if (!m_is_obj(thisv)) return 0;
    MValue v = m_object_get(m_as_obj(thisv), m_ptr_value(ascii("\x01" "ES")));
    return v != M_UNDEFINED && m_to_number_value(vm, v) == 1;
}

static MValue native_es_close(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    if (!es_is_source(vm, thisv))
        m_throw_named(vm, "TypeError", "EventSource.prototype.close called on a non-EventSource receiver");
    ESConn* c = es_slot_by_source(m_as_obj(thisv));
    if (!c) return M_UNDEFINED;      /* already closed */
    c->generation++;
    es_teardown_fd(c);
    c->state = ST_CLOSED;
    es_slot_free_buffers(c);
    es_set_rs(c, 2);
    c->active = 0;                    /* the slot is released */
    return M_UNDEFINED;
}

static MValue native_es_add_listener(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    if (!es_is_source(vm, thisv))
        m_throw_named(vm, "TypeError", "EventSource.prototype.addEventListener called on a non-EventSource receiver");
    if (argc < 2 || !m_is_string(args[0]) || !m_is_fn(args[1]))
        m_throw_named(vm, "TypeError", "addEventListener requires (type, listener)");
    MString* type = (MString*)m_as_ptr(args[0]);
    MObject* self = m_as_obj(thisv);
    MValue mv = m_object_get(self, m_ptr_value(ascii("\x01L")));
    MObject* mapO = NULL;
    if (m_is_obj(mv)) mapO = m_as_obj(mv);
    else {
        mapO = m_object_new();
        m_object_set(self, m_ptr_value(ascii("\x01L")), m_obj_value(mapO));
    }
    char* tname = m_str_utf8dup(type);
    MValue lv = m_object_get(mapO, value_key(tname));
    MArray* list = NULL;
    if (m_is_arr(lv)) list = m_as_arr(lv);
    else {
        list = m_array_new();
        m_object_set(mapO, value_key(tname), m_arr_value(list));
    }
    /* node: duplicates are added once each? — node adds the same listener
     * twice if asked twice; mirror that (no dedup) */
    m_array_resize(list, list->len + 1);
    list->items[list->len - 1] = args[1];
    free(tname);
    return M_UNDEFINED;
}

static MValue native_es_remove_listener(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    if (!es_is_source(vm, thisv))
        m_throw_named(vm, "TypeError", "EventSource.prototype.removeEventListener called on a non-EventSource receiver");
    if (argc < 2 || !m_is_string(args[0]) || !m_is_fn(args[1]))
        m_throw_named(vm, "TypeError", "removeEventListener requires (type, listener)");
    MString* type = (MString*)m_as_ptr(args[0]);
    MObject* self = m_as_obj(thisv);
    MValue mv = m_object_get(self, m_ptr_value(ascii("\x01L")));
    if (!m_is_obj(mv)) return M_UNDEFINED;
    char* tname = m_str_utf8dup(type);
    MValue lv = m_object_get(m_as_obj(mv), value_key(tname));
    free(tname);
    if (!m_is_arr(lv)) return M_UNDEFINED;
    MArray* list = m_as_arr(lv);
    for (uint32_t i = 0; i < list->len; i++) {
        if (list->items[i] == args[1]) {
            for (uint32_t j = i; j + 1 < list->len; j++) list->items[j] = list->items[j + 1];
            list->items[list->len - 1] = M_UNDEFINED;
            m_array_resize(list, list->len - 1);
            return M_UNDEFINED;
        }
    }
    return M_UNDEFINED;
}

/* the hidden reconnect tick — named "\x01reconnect" in the methods
 * segment; never attached to the prototype; the timer wheel roots it */
static MValue native_es_reconnect_tick(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 3 || !m_is_obj(args[0])) return M_UNDEFINED;
    ESConn* c = es_slot_by_source(m_as_obj(args[0]));
    if (!c) return M_UNDEFINED;
    uint32_t gen = (uint32_t)m_to_number_value(vm, args[1]);
    int phase = argc >= 4 ? (int)m_to_number_value(vm, args[3]) : 1;
    if (gen != c->generation || c->rs == 2) return M_UNDEFINED; /* stale tick */
    if (phase == 0) {
        /* the t=0 error event: the connect was refused synchronously */
        es_set_rs(c, 0);
        es_dispatch(vm, c, "error", NULL, 0, 0);
        c->generation++;
        es_arm_tick(vm, c, c->retryMs, 1);
        return M_UNDEFINED;
    }
    /* redial the stored endpoint */
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int started = 0;
    if (fd >= 0) {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET;
        sa.sin_port = htons(c->dialPort);
        inet_pton(AF_INET, c->dialAddr, &sa.sin_addr);
        int cr = connect(fd, (struct sockaddr*)&sa, sizeof sa);
        if (cr == 0 || errno == EINPROGRESS) {
            c->fd = fd;
            c->state = ST_CONNECTING;
            loop_add(fd, MIKRO_POLL_WRITE);
            started = 1;
        } else {
            close(fd);
        }
    }
    if (!started) es_fail_soft(vm, c);   /* error + arm the next retry */
    return M_UNDEFINED;
}

static const MNativeEntry kEventSourceCtorNatives[] = {
    {"EventSource", native_eventsource_ctor},
};
static const MNativeEntry kEventSourceMethodsNatives[] = {
    {"close", native_es_close},
    {"addEventListener", native_es_add_listener},
    {"removeEventListener", native_es_remove_listener},
    {"\x01reconnect", native_es_reconnect_tick},
};

const MNativeEntry* m_eventsource_ctor_natives(uint32_t* count) {
    *count = sizeof kEventSourceCtorNatives / sizeof kEventSourceCtorNatives[0];
    return kEventSourceCtorNatives;
}
const MNativeEntry* m_eventsource_methods_natives(uint32_t* count) {
    *count = sizeof kEventSourceMethodsNatives / sizeof kEventSourceMethodsNatives[0];
    return kEventSourceMethodsNatives;
}
