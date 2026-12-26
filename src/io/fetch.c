/*
 * fetch — the loop-integrated HTTP/1.x client tier. See src/fetch.h for
 * the binding contract. Node's undici fetch is intentionally not the
 * model; mikro settles at the head and streams the body. In-flight
 * exchanges are bounded (FETCH_MAX_EXCHANGES); overflow parks in a
 * bounded FIFO queue (FETCH_MAX_QUEUED) — see the queue section below.
 */
#include "fetch.h"
#include "loop.h"

/* tier-internal forwards (the body table lives early in the file) */
static MValue make_reason(VM* vm, const char* name, const char* message,
                          const char* code);
static MValue promise_rejected(VM* vm, MValue reason);
static void roots_exchange(void);
static void roots_queue(void);
static void queue_promote(void);
static void queue_arm_sweep(void);
static const char* fetch_errno_code(int e);
static int aborted_signal(MValue signal);
#include "url.h"
#include "httpsmap.h"
#include "host.h"
#include "events.h"
#include "timer.h"
#include "modules.h"
#include "object.h"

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
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define FETCH_TIMEOUT_MS 30000
#define FETCH_CONNECT_MS 10000
#define FETCH_HEADER_MAX (16u * 1024u)
#define FETCH_BODY_MAX (16u * 1024u * 1024u)
#define FETCH_MAX_REDIRECT 5
#define MAX_PAIRS 96

static MObject* sHeadersProto;
static MObject* sResponseProto;
static MObject* sControllerProto;
static MObject* sSignalProto;
static int fetch_inited;

static MValue hidden_key(const char* s) {
    char buf[64];
    size_t n = snprintf(buf, sizeof buf, "\x01%s", s);
    return m_ptr_value(m_string_new(buf, (uint32_t)n));
}

static MValue value_key(const char* s) {
    return m_ptr_value(m_string_new(s, (uint32_t)strlen(s)));
}

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;
}

/* ───────────────────── header pair list (C side) ───────────────────── */

typedef struct {
    char key[128];
    char value[2048];
} CPair;
typedef struct {
    CPair items[MAX_PAIRS];
    size_t len;
} CPairList;

static void pairs_add(CPairList* pl, const char* k, const char* v) {
    if (pl->len >= MAX_PAIRS) return;
    size_t kl = strlen(k);
    size_t vl = strlen(v);
    if (kl >= sizeof pl->items[0].key) kl = sizeof pl->items[0].key - 1;
    if (vl >= sizeof pl->items[0].value) vl = sizeof pl->items[0].value - 1;
    memcpy(pl->items[pl->len].key, k, kl); pl->items[pl->len].key[kl] = '\0';
    memcpy(pl->items[pl->len].value, v, vl); pl->items[pl->len].value[vl] = '\0';
    pl->len++;
}
static const char* pairs_get(const CPairList* pl, const char* lowerName) {
    for (size_t i = 0; i < pl->len; i++)
        if (strcmp(pl->items[i].key, lowerName) == 0) return pl->items[i].value;
    return NULL;
}

static void str_lower(char* dst, size_t dstLen, const char* src, size_t srcLen) {
    size_t n = srcLen < dstLen - 1 ? srcLen : dstLen - 1;
    for (size_t i = 0; i < n; i++) {
        char c = src[i];
        dst[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    dst[n] = '\0';
}
/* header values must not carry CR/lf — strip them */
static void sanitize_value(char* dst, size_t dstLen, const char* src) {
    size_t i = 0;
    for (size_t j = 0; src[j] && i < dstLen - 1; j++) {
        char c = src[j];
        if (c == '\r' || c == '\n') continue;
        dst[i++] = c;
    }
    dst[i] = '\0';
}
/* RFC 7230 §3.2.6 token charset — anything else is an invalid
 * header name (node throws for it; we refuse the same way) */
static int header_name_ok(const char* s, size_t n) {
    if (n == 0) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                 (c >= '0' && c <= '9');
        if (!ok) ok = (c == '!' || c == '#' || c == '$' || c == '%' ||
                       c == '&' || c == '\'' || c == '*' || c == '+' ||
                       c == '-' || c == '.' || c == '^' || c == '_' ||
                       c == '`' || c == '|' || c == '~');
        if (!ok) return 0;
    }
    return 1;
}

/* ───────────────────── the Headers class ───────────────────── */

#define H_LIST hidden_key("hl") /* hidden flat [name, value, …] array */

static MArray* headers_list(MObject* h) {
    MValue v = m_object_get(h, H_LIST);
    return m_is_arr(v) ? m_as_arr(v) : NULL;
}

static MValue headers_make_empty(void) {
    MObject* o = m_object_new();
    o->proto = sHeadersProto;
    m_object_set(o, H_LIST, m_arr_value(m_array_new()));
    return m_obj_value(o);
}

static void headers_set_lower(MObject* h, const char* name, size_t nameLen,
                              const char* value, VM* vm) {
    char lower[128];
    str_lower(lower, sizeof lower, name, nameLen);
    if (vm && !header_name_ok(lower, strlen(lower)))
        m_throw_named(vm, "TypeError", "Headers: invalid header name");
    MArray* list = headers_list(h);
    if (!list) {
        list = m_array_new();
        m_object_set(h, H_LIST, m_arr_value(list));
    }
    /* find and overwrite (case-insensitive; first wins for duplicates
     * per Headers set()) */
    for (uint32_t i = 0; i + 1 < list->len; i += 2) {
        MValue k = list->items[i];
        if (m_is_string(k)) {
            MString* ks = (MString*)m_as_ptr(k);
            if (m_string_eq_ascii(ks, lower)) {
                char san[2048];
                sanitize_value(san, sizeof san, value);
                m_array_set(list, i + 1,
                            m_ptr_value(m_string_new(san, (uint32_t)strlen(san))));
                return;
            }
        }
    }
    char san[2048];
    sanitize_value(san, sizeof san, value);
    m_array_set(list, list->len, m_ptr_value(m_string_new(lower, (uint32_t)strlen(lower))));
    m_array_set(list, list->len, m_ptr_value(m_string_new(san, (uint32_t)strlen(san))));
}


/* a bounded C-string view of an MString for the wire/header paths:
 * encodes to UTF-8;
 * prefers the caller's stack buffer, heap-allocates past the cap and
 * reports that through *heap so the caller frees */
static char* wire_view(const MString* s, char* stackBuf, size_t cap, int* heap) {
    uint32_t n = 0;
    char* v = m_string_utf8(s, &n);
    *heap = 0;
    if (n < cap) {
        memcpy(stackBuf, v, n);
        stackBuf[n] = '\0';
        free(v);
        return stackBuf;
    }
    *heap = 1;
    return v; /* over cap: the caller frees the returned pointer */
}

static const char* headers_get_lower(MObject* h, const char* lower) {
    MArray* list = headers_list(h);
    if (!list) return NULL;
    for (uint32_t i = 0; i + 1 < list->len; i += 2) {
        MValue k = list->items[i];
        if (m_is_string(k)) {
            MString* ks = (MString*)m_as_ptr(k);
            if (m_string_eq_ascii(ks, lower)) {
                if (m_is_string(list->items[i + 1])) {
                    /* header values live until the next call: a static
                     * ring of bounded buffers keeps the const char*
                     * contract without changing call shapes */
                    static char sb[4][512];
                    static int sbRot;
                    char* dst = sb[sbRot];
                    sbRot = (sbRot + 1) % 4;
                    int heap2 = 0;
                    char* v = wire_view((MString*)m_as_ptr(list->items[i + 1]), dst, sizeof sb[0], &heap2);
                    if (heap2) { snprintf(dst, sizeof sb[0], "%s", v); free(v); }
                    return dst;
                }
            }
        }
    }
    return NULL;
}

static int pairs_from_headers(VM* vm, CPairList* pl, MObject* h) {
    (void)vm;
    MArray* list = headers_list(h);
    if (!list) return 0;
    for (uint32_t i = 0; i + 1 < list->len; i += 2) {
        if (!m_is_string(list->items[i])) continue;
        char kbuf[512], vbuf[512];
        int kh = 0, vh = 0;
        char* k = wire_view((MString*)m_as_ptr(list->items[i]), kbuf, sizeof kbuf, &kh);
        if (!header_name_ok(k, strlen(k))) {
            if (kh) free(k);
            return -1;
        }
        if (m_is_string(list->items[i + 1])) {
            char* v = wire_view((MString*)m_as_ptr(list->items[i + 1]), vbuf, sizeof vbuf, &vh);
            char san[2048];
            sanitize_value(san, sizeof san, v);
            pairs_add(pl, k, san);
            if (vh) free(v);
        } else {
            pairs_add(pl, k, "");
        }
        if (kh) free(k);
    }
    return 0;
}

static int pairs_from_plain_object(VM* vm, CPairList* pl, MObject* o) {
    (void)vm;
    for (uint32_t i = 0; i < o->count; i++) {
        MValue k = o->props[i].key;
        MValue v = o->props[i].val;
        if (!m_is_string(k)) continue;
        MString* ks = (MString*)m_as_ptr(k);
        if (ks->len > 0 && ks->units[0] == 0x01) continue; /* hidden */
        char lower[128];
        char ksrc[128];
        int kh2 = 0;
        char* kv = wire_view(ks, ksrc, sizeof ksrc, &kh2);
        str_lower(lower, sizeof lower, kv, strlen(kv));
        if (kh2) free(kv);
        if (!header_name_ok(lower, strlen(lower)))
            return -1;
        char valueBuf[2048];
        MValue sv = m_is_string(v) ? v : m_ptr_value(m_value_string(v));
        int vh2 = 0;
        char* vv = wire_view((MString*)m_as_ptr(sv), valueBuf, sizeof valueBuf, &vh2);
        char san[2048];
        sanitize_value(san, sizeof san, vv);
        pairs_add(pl, lower, san);
        if (vh2) free(vv);
    }
    return 0;
}

/* find the CRLFCRLF head/body separator (or SIZE_MAX) */
static size_t find_head_end(const uint8_t* buf, size_t n) {
    if (n < 4) return SIZE_MAX;
    for (size_t i = 0; i + 3 < n; i++)
        if (buf[i] == '\r' && buf[i + 1] == '\n' &&
            buf[i + 2] == '\r' && buf[i + 3] == '\n')
            return i;
    return SIZE_MAX;
}

/* ───────────────────── HTTP/1.x client core ───────────────────── */

typedef struct {
    int status;
    char phrase[128];
    CPairList headers;
    uint8_t* body;       /* heap; caller frees */
    size_t bodyLen;
} FetchResponse;

static void response_free(FetchResponse* r) { free(r->body); r->body = NULL; }

/* ───────────────────── : the streaming body tier ─────────────────────
 * exchange splits at the head: the fetch promise settles on headers
 * (node's law), the body arrives on the loop fd dispatch — the
 * substrate's third consumer. res.body is async-iterable; text()/
 * json()/arrayBuffer() await completion. Arrival batches are
 * wire-dependent : consumers and gates pin joined content.
 * No backpressure (out-of-profile): FETCH_BODY_MAX bounds the stream; past
 * it the body settles to an overflow error. */

#define FETCH_MAX_BODIES 32

typedef struct {
    int active;
    int fd;
    MValue responseV;    /* the JS Response — roots the table slot  */
    int framing;         /* 0 = content-length, 1 = chunked, 2 = eof */
    size_t contentLen;   /* CL mode: the total body bytes           */
    int done;            /* framing complete (text() settles)       */
    uint8_t* acc;        /* decoded bytes                          */
    size_t accLen, accCap;
    size_t iterDelivered;/* how far the iterator consumer got      */
    MValue iterPending;  /* the pending next() promise value       */
    MValue textPending;  /* the pending text()/arrayBuffer() value */
    int discard;         /* redirect-hop drain mode: accounting-only
                          * body_take (no accumulation); completion
                          * routes to exchange_discard_done */
    int exchangeSlot;    /* discard mode: 1-based sExchanges index */
    int iterated;        /* iter or text — never both (the lock)   */
    int textIsJson;      /* body_complete composes the face's value */
    int textIsBytes;
    /* chunked parser state */
    int chPhase;         /* 0 size-line, 1 data, 2 data-crlf       */
    size_t chRemain;
    uint8_t* raw;        /* wire bytes not yet parsed              */
    size_t rawLen, rawCap;
} FetchBody;

static FetchBody sBodies[FETCH_MAX_BODIES];
static MValue body_result_object(VM* vm, int done, MValue value);

/* JSON.parse when the face is json(); a parse failure leaves the
 * string unparsed (the streaming faces' law) */
static MValue body_json_or_keep(VM* vm, MValue val) {
    int jsonIdx = host_global_index("JSON");
    MValue jsonVal = jsonIdx >= 0 ? m_vm_global_at(vm, jsonIdx) : M_UNDEFINED;
    MValue parseFn = m_is_obj(jsonVal)
        ? m_object_get(m_as_obj(jsonVal), value_key("parse")) : M_UNDEFINED;
    if (!m_is_fn(parseFn)) return val;
    int threw = 0;
    MValue parsed = m_call_absorbing_this2(vm, parseFn, jsonVal,
                                           val, M_UNDEFINED, &threw);
    return threw ? val : parsed;
}

static void body_slot_release(FetchBody* b) {
    free(b->acc); b->acc = NULL;
    free(b->raw); b->raw = NULL;
    b->accLen = b->accCap = b->rawLen = b->rawCap = 0;
    b->done = 0;             /* a released slot is pristine */
    b->iterDelivered = 0;
    b->iterated = 0;
    b->textIsJson = 0;
    b->textIsBytes = 0;
    b->discard = 0;
    b->exchangeSlot = 0;
    b->active = 0;
    b->responseV = M_UNDEFINED;
    b->iterPending = M_UNDEFINED;
    b->textPending = M_UNDEFINED;
}

static void roots_body(void) {
    for (int i = 0; i < FETCH_MAX_BODIES; i++) {
        FetchBody* b = &sBodies[i];
        if (!b->active) continue;
        if (b->responseV != M_UNDEFINED) gc_mark_v(b->responseV);
        if (b->iterPending != M_UNDEFINED) gc_mark_v(b->iterPending);
        if (b->textPending != M_UNDEFINED) gc_mark_v(b->textPending);
    }
    /* the lazily-minted fetch-family protos — GC slab singletons */
    if (sHeadersProto) gc_mark_any(sHeadersProto);
    if (sResponseProto) gc_mark_any(sResponseProto);
    if (sControllerProto) gc_mark_any(sControllerProto);
    if (sSignalProto) gc_mark_any(sSignalProto);
}
void m_fetch_gc_boot(void) { gc_add_roots(roots_body); gc_add_roots(roots_exchange); gc_add_roots(roots_queue); }

/* mint the acc slice [from, len) as a Buffer (unit-per-byte) */
static MValue body_slice_value(const uint8_t* p, size_t n) {
    MString* units = gc_alloc(GC_STRING, sizeof(MString) + (n ? n : 1) * sizeof(uint16_t));
    units->len = (uint32_t)n;
    units->hash = 0;
    for (size_t i = 0; i < n; i++) units->units[i] = (uint16_t)p[i];
    return m_buffer_value(m_buffer_new(units));
}

/* the whole-bodies string face (text()'s value): acc as unit-per-byte
 * MString — the same shape response_make's hidden bd carried, so the
 * settled text() path stays byte-identical with the buffered era */
static MValue body_text_value(const uint8_t* p, size_t n) {
    MString* s = m_string_new((const char*)p, (uint32_t)n);
    return m_ptr_value(s);
}

/* redirect-hop drain completion/failure (defined below, in the
 * exchange tier) */
static int te_has_chunked(const char* te);
static void exchange_discard_done(VM* vm, int exIdx0);
static void exchange_discard_failed(VM* vm, int exIdx0, const char* msg);

/* fail the whole body (overflow / protocol death): reject everyone */
static void body_fail(VM* vm, FetchBody* b, const char* msg) {
    if (b->discard) {
        int slot = b->exchangeSlot;
        body_slot_release(b);
        exchange_discard_failed(vm, slot - 1, msg);
        return;
    }
    MValue reason = make_reason(vm, "TypeError", msg, NULL);
    if (b->iterPending != M_UNDEFINED) {
        MValue pv = b->iterPending;
        b->iterPending = M_UNDEFINED;
        if (m_is_promise(pv)) m_promise_settle(vm, m_as_promise(pv), 2, reason);
    }
    if (b->textPending != M_UNDEFINED) {
        MValue pv = b->textPending;
        b->textPending = M_UNDEFINED;
        if (m_is_promise(pv)) m_promise_settle(vm, m_as_promise(pv), 2, reason);
    }
    if (b->fd >= 0) { loop_del(b->fd); close(b->fd); b->fd = -1; }
    body_slot_release(b);
}

/* framing complete: settle the iterator (done) and the text waiter */
static void body_complete(VM* vm, FetchBody* b) {
    b->done = 1;
    if (b->fd >= 0) { loop_del(b->fd); close(b->fd); b->fd = -1; }
    if (b->discard) {
        int slot = b->exchangeSlot;
        body_slot_release(b);
        exchange_discard_done(vm, slot - 1);
        return;
    }
    /* hand the decoded bytes to the JS side and release the C slot NOW:
     * a completed body nobody has consumed must not pin a body slot —
     * a fan-out of fire-and-forget fetches drained the pool, so every
     * later fetch failed "too many concurrent bodies". The bytes live in
     * a GC-managed Buffer on the Response and its body object instead;
     * the faces serve from the stash once "bi"/"b" are cleared. */
    if (m_is_obj(b->responseV)) {
        MValue bd = body_slice_value(b->acc ? b->acc : (const uint8_t*)"",
                                     b->accLen);
        MObject* self = m_as_obj(b->responseV);
        m_object_set(self, hidden_key("bd"), bd);
        m_object_set(self, hidden_key("bi"), M_UNDEFINED);
        MValue bodyoV = m_object_get(self, value_key("body"));
        if (m_is_obj(bodyoV)) {
            MObject* bodyo = m_as_obj(bodyoV);
            m_object_set(bodyo, hidden_key("bd"), bd);
            m_object_set(bodyo, hidden_key("bdOff"), m_number_value((double)b->iterDelivered));
            m_object_set(bodyo, hidden_key("b"), M_UNDEFINED);
        }
    }
    if (b->iterPending != M_UNDEFINED) {
        MValue pv = b->iterPending;
        b->iterPending = M_UNDEFINED;
        if (m_is_promise(pv))
            m_promise_settle(vm, m_as_promise(pv), 1,
                             body_result_object(vm, 1, M_UNDEFINED));
    }
    if (b->textPending != M_UNDEFINED) {
        MValue pv = b->textPending;
        b->textPending = M_UNDEFINED;
        if (m_is_promise(pv)) {
            MValue val;
            if (b->textIsBytes)
                val = body_slice_value(b->acc, b->accLen);
            else {
                val = body_text_value(b->acc, b->accLen);
                if (b->textIsJson) val = body_json_or_keep(vm, val);
            }
            m_promise_settle(vm, (MPromise*)m_as_ptr(pv), 1, val);
        }
    }
    /* the slot is released at completion now — the waiters (if any)
     * consumed synchronously above; the stash on the JS side serves
     * late consumers */
    body_slot_release(b);
}

/* yield the undelivered acc bytes to the iterator now (or park it) */
static void body_iter_push(VM* vm, FetchBody* b) {
    if (b->iterPending == M_UNDEFINED) return;
    if (b->accLen > b->iterDelivered) {
        MValue pv = b->iterPending;
        b->iterPending = M_UNDEFINED;
        size_t n = b->accLen - b->iterDelivered;
        MValue chunk = body_slice_value(b->acc + b->iterDelivered, n);
        b->iterDelivered = b->accLen;
        if (m_is_promise(pv))
            m_promise_settle(vm, m_as_promise(pv), 1,
                             body_result_object(vm, 0, chunk));
    }
}

/* append decoded bytes, enforce the cap, notify the consumer */
static void body_take(VM* vm, FetchBody* b, const uint8_t* p, size_t n) {
    if (b->discard) {
        /* redirect-hop drain: wire-byte accounting only — the framing
         * parsers drive completion off accLen; nothing is kept, nothing
         * is delivered to a consumer (there is none). */
        (void)p;
        b->accLen += n;
        if (b->accLen > FETCH_BODY_MAX)
            body_fail(vm, b, "fetch failed: response body too large");
        return;
    }
    if (b->accLen + n > b->accCap) {
        size_t ncap = b->accCap ? b->accCap * 2 : 4096;
        while (ncap < b->accLen + n) ncap *= 2;
        uint8_t* grown = realloc(b->acc, ncap);
        if (!grown) m_fatal("out of memory");
        b->acc = grown;
        b->accCap = ncap;
    }
    memcpy(b->acc + b->accLen, p, n);
    b->accLen += n;
    if (b->accLen > FETCH_BODY_MAX) {
        body_fail(vm, b, "fetch failed: response body too large");
        return;
    }
    body_iter_push(vm, b);
}

/* the chunked state machine over the raw wire bytes */
static void body_parse_chunked(VM* vm, FetchBody* b) {
    for (;;) {
        if (b->chPhase == 0) { /* size line */
            uint8_t* nl = memchr(b->raw, '\n', b->rawLen);
            if (!nl) {
                if (b->rawLen > 64) { body_fail(vm, b, "fetch failed: malformed chunked body"); return; }
                return;
            }
            size_t lineLen = (size_t)(nl - b->raw);
            char tmp[64];
            if (lineLen > sizeof tmp - 1) lineLen = sizeof tmp - 1;
            memcpy(tmp, b->raw, lineLen);
            tmp[lineLen] = 0;
            char* semi = strchr(tmp, ';'); /* ignore extensions */
            if (semi) *semi = 0;
            char* cut = strchr(tmp, '\r');
            if (cut) *cut = 0;
            unsigned long long v = strtoull(tmp, NULL, 16);
            memmove(b->raw, b->raw + lineLen + 1, b->rawLen - lineLen - 1);
            b->rawLen -= lineLen + 1;
            if (!b->active) return;
            if (v == 0) { /* terminal: expect the final CRLF (tolerate absent) */
                body_complete(vm, b);
                return;
            }
            b->chRemain = (size_t)v;
            b->chPhase = 1;
        } else if (b->chPhase == 1) {
            if (b->rawLen == 0) return;
            size_t n = b->rawLen < b->chRemain ? b->rawLen : b->chRemain;
            body_take(vm, b, b->raw, n);
            if (!b->active && !b->done) return;
            if (b->done) return; /* overflow failed us */
            memmove(b->raw, b->raw + n, b->rawLen - n);
            b->rawLen -= n;
            b->chRemain -= n;
            if (b->chRemain == 0) b->chPhase = 2;
        } else { /* the CRLF after a chunk's data */
            while (b->rawLen >= 2 && b->chPhase == 2) {
                if (b->raw[0] == '\r' && b->raw[1] == '\n') {
                    memmove(b->raw, b->raw + 2, b->rawLen - 2);
                    b->rawLen -= 2;
                    b->chPhase = 0;
                } else if (b->raw[0] == '\n') { /* lenient */
                    memmove(b->raw, b->raw + 1, b->rawLen - 1);
                    b->rawLen -= 1;
                    b->chPhase = 0;
                } else {
                    body_fail(vm, b, "fetch failed: malformed chunked body");
                    return;
                }
            }
            if (b->chPhase == 2) return;
        }
    }
}

static void body_parse_cl(VM* vm, FetchBody* b) {
    if (b->accLen >= b->contentLen) {
        /* surplus raw (pipelined noise) ignored; framing satisfied */
        body_complete(vm, b);
        return;
    }
    if (b->rawLen == 0) return;
    size_t need = b->contentLen - b->accLen;
    size_t n = b->rawLen < need ? b->rawLen : need;
    body_take(vm, b, b->raw, n);
    if (!b->active) return;
    memmove(b->raw, b->raw + n, b->rawLen - n);
    b->rawLen -= n;
    if (b->accLen == b->contentLen) body_complete(vm, b);
}

/* the demux tail: net.c hands unknown-fd events here */
void m_fetch_body_ready(VM* vm, int fd, int revents) {
    FetchBody* b = NULL;
    for (int i = 0; i < FETCH_MAX_BODIES; i++)
        if (sBodies[i].active && sBodies[i].fd == fd) { b = &sBodies[i]; break; }
    if (!b) return;
    for (;;) {
        if (revents & MIKRO_POLL_READ) {
            uint8_t chunk[16384];
            ssize_t n = read(fd, chunk, sizeof chunk);
            if (n > 0) {
                if (b->done) continue; /* terminal garbage: the loop
                                          ends on its own below */
                if (b->rawLen + (size_t)n > b->rawCap) {
                    size_t ncap = b->rawCap ? b->rawCap * 2 : 8192;
                    while (ncap < b->rawLen + (size_t)n) ncap *= 2;
                    uint8_t* grown = realloc(b->raw, ncap);
                    if (!grown) m_fatal("out of memory");
                    b->raw = grown;
                    b->rawCap = ncap;
                }
                memcpy(b->raw + b->rawLen, chunk, (size_t)n);
                b->rawLen += (size_t)n;
                if (b->framing == 0) body_parse_cl(vm, b);
                else if (b->framing == 1) body_parse_chunked(vm, b);
                else body_take(vm, b, b->raw, b->rawLen), b->rawLen = 0;
                if (!b->active || b->done) return;
                if ((size_t)n < sizeof chunk) return; /* drained for now */
                continue;
            }
            if (n == 0) { /* EOF: complete (eof framing) or early-cut */
                if (!b->done) {
                    if (b->framing == 1)
                        body_fail(vm, b, "fetch failed: chunked body ended early");
                    else if (b->framing == 0 && b->accLen < b->contentLen)
                        body_fail(vm, b, "fetch failed: premature EOF");
                    else
                        body_complete(vm, b);
                }
                return;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
            body_fail(vm, b, "fetch failed: connection reset");
            return;
        }
        return;
    }
}

static const char* reason_phrase(int code) {
    switch (code) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 303: return "See Other";
        case 304: return "Not Modified";
        case 307: return "Temporary Redirect";
        case 308: return "Permanent Redirect";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default: return "";
    }
}

/* parse a head block (status line + headers, CRLF-terminated lines) */
static int parse_head(uint8_t* head, size_t headLen, FetchResponse* out) {
    memset(out, 0, sizeof *out);
    /* status line */
    size_t i = 0;
    while (i < headLen && head[i] != '\r') i++;
    if (i + 1 >= headLen || head[i + 1] != '\n') return -1;
    const char* line = (const char*)head;
    size_t lineLen = i;
    /* HTTP/x.y SP status SP phrase */
    size_t sp1 = 0;
    while (sp1 < lineLen && line[sp1] != ' ') sp1++;
    if (sp1 + 1 >= lineLen) return -1;
    size_t sp2 = sp1 + 1;
    while (sp2 < lineLen && line[sp2] != ' ') sp2++;
    char codeBuf[8];
    size_t cl = sp2 - sp1 - 1;
    if (cl == 0 || cl >= sizeof codeBuf) return -1;
    memcpy(codeBuf, line + sp1 + 1, cl);
    codeBuf[cl] = '\0';
    int status = atoi(codeBuf);
    if (status <= 0) return -1;
    out->status = status;
    if (sp2 < lineLen) {
        size_t phLen = lineLen - sp2 - 1;
        if (phLen >= sizeof out->phrase) phLen = sizeof out->phrase - 1;
        memcpy(out->phrase, line + sp2 + 1, phLen);
        out->phrase[phLen] = '\0';
    } else {
        out->phrase[0] = '\0';
    }
    /* headers */
    size_t pos = i + 2;
    while (pos < headLen) {
        size_t eol = pos;
        while (eol < headLen && head[eol] != '\r') eol++;
        if (eol + 1 >= headLen || head[eol + 1] != '\n') {
            return -1;
        }
        size_t len = eol - pos;
        if (len > 0) {
            size_t colon = 0;
            while (colon < len && head[pos + colon] != ':') colon++;
            if (colon > 0 && colon < len) {
                char lower[128];
                str_lower(lower, sizeof lower, (const char*)head + pos, colon);
                const char* vs = (const char*)head + pos + colon + 1;
                size_t vl = len - colon - 1;
                while (vl > 0 && (*vs == ' ' || *vs == '\t')) { vs++; vl--; }
                while (vl > 0 && (vs[vl - 1] == ' ' || vs[vl - 1] == '\t')) vl--;
                char value[2048];
                if (vl >= sizeof value) vl = sizeof value - 1;
                memcpy(value, vs, vl);
                value[vl] = '\0';
                pairs_add(&out->headers, lower, value);
            }
        }
        pos = eol + 2;
    }
    if (out->phrase[0] == '\0') {
        const char* rp = reason_phrase(out->status);
        size_t rl = strlen(rp);
        if (rl >= sizeof out->phrase) rl = sizeof out->phrase - 1;
        memcpy(out->phrase, rp, rl);
        out->phrase[rl] = '\0';
    }
    return 0;
}


/* perform one request/response exchange; caller splits head from body */
/* ───────────────────── the async exchange tier ─────────────────────
 * fetch's connect→send→head phase as a loop-driven state machine.
 * Historically this ran inline on the JS stack (a blocking universe);
 * it registers its fd with the loop and settles the promise when the
 * head is complete — node's settle-at-head law — with genuinely
 * concurrent in-flight exchanges (the point of the exercise).
 * The response BODY streams exactly as before (the streaming tier owns
 * fd dispatch past the head); redirect hops drain-and-discard through
 * the same tier in discard mode.
 * Bounds: FETCH_MAX_EXCHANGES concurrent exchanges.
 * Deadline: FETCH_TIMEOUT_MS overall (a C-timer watchdog that fires
 * even with a silent peer) plus per-phase checks. */

#define FETCH_MAX_EXCHANGES 16

/* forward declarations (the tier sits above the streaming/JS-facing
 * sections; the body tier above the tier). The exchange-facing trio is
 * declared after the struct below. */
static int body_begin(VM* vm, FetchResponse* resp, int framing,
                      size_t contentLen, int64_t fd,
                      uint8_t* raw, size_t rawLen, MValue* outRes);
static void body_begin_discard(VM* vm, int framing, size_t contentLen,
                               int fd, uint8_t* raw, size_t rawLen,
                               int exchangeSlot);

typedef enum { EX_CONNECT = 0, EX_SEND = 1, EX_READ_HEAD = 2 } FetchExPhase;

typedef struct FetchExchange {
    int active;
    int phase;
    int fd;             /* -1 once handed to the body tier / released */
    VM* vm;
    MValue promiseV;    /* pending fetch promise (GC-rooted) */
    MValue signalV;     /* AbortSignal or M_UNDEFINED (GC-rooted) */
    UrlParts* cur;      /* heap copy of the (lane-rewritten) target */
    char method[32];
    char hostHeader[312]; /* the lane keeps the original authority; "" = derived */
    uint8_t* body;      /* owned request-body bytes; NULL after drop/absent */
    size_t bodyLen;
    CPairList* reqHeaders; /* heap copy */
    int redirectMode;   /* 0 follow, 1 manual */
    int hop;
    uint8_t* sendBuf;
    size_t sendLen, sendOff;
    uint8_t* raw;       /* head accumulation (bounded by FETCH_HEADER_MAX) */
    size_t rawLen, rawCap;
    int64_t deadline;
    int watchdogId;     /* ctimer id; -1 once cancelled */
    char location[4104];   /* set on redirect hops (head parse) */
    int redirectStatus;
} FetchExchange;

static FetchExchange sExchanges[FETCH_MAX_EXCHANGES];

static void exchange_head_ready(VM* vm, FetchExchange* ex, size_t sep);
static void exchange_discard_done(VM* vm, int exIdx0);
static void exchange_discard_failed(VM* vm, int exIdx0, const char* msg);

static void roots_exchange(void) {
    for (int i = 0; i < FETCH_MAX_EXCHANGES; i++) {
        if (!sExchanges[i].active) continue;
        if (sExchanges[i].promiseV != M_UNDEFINED) gc_mark_v(sExchanges[i].promiseV);
        if (sExchanges[i].signalV != M_UNDEFINED) gc_mark_v(sExchanges[i].signalV);
    }
}

/* claim a free exchange slot without minting a promise (the queue
 * path brings its own pre-built promise) */
static FetchExchange* exchange_slot(void) {
    for (int i = 0; i < FETCH_MAX_EXCHANGES; i++) {
        if (sExchanges[i].active) continue;
        FetchExchange* ex = &sExchanges[i];
        memset(ex, 0, sizeof *ex);
        ex->active = 1;
        ex->phase = EX_CONNECT;
        ex->fd = -1;
        ex->vm = NULL;
        ex->promiseV = M_UNDEFINED;
        ex->signalV = M_UNDEFINED;
        ex->redirectMode = 0;
        ex->watchdogId = -1;
        ex->hop = 0;
        return ex;
    }
    return NULL;
}

static FetchExchange* exchange_take(VM* vm, MValue* outPromise) {
    FetchExchange* ex = exchange_slot();
    if (!ex) return NULL;
    ex->vm = vm;
    MPromise* p = m_promise_new();
    ex->promiseV = m_promise_value(p);
    *outPromise = ex->promiseV;
    return ex;
}

static void exchange_free_parts(FetchExchange* ex) {
    free(ex->sendBuf); ex->sendBuf = NULL; ex->sendLen = ex->sendOff = 0;
    free(ex->raw); ex->raw = NULL; ex->rawLen = ex->rawCap = 0;
    free(ex->body); ex->body = NULL; ex->bodyLen = 0;
    free(ex->reqHeaders); ex->reqHeaders = NULL;
    free(ex->cur); ex->cur = NULL;
}

/* FetchExchange-typed forwards (the typedef lands above this comment) */
static void exchange_release(FetchExchange* ex);
static void exchange_begin(FetchExchange* ex);
static void exchange_watchdog(VM* vm, void* ud);

/* ───────────────────── the bounded FIFO queue ─────────────────────
 * When all FETCH_MAX_EXCHANGES exchange slots are occupied, fetch
 * mints a pending promise and PARKS the fully-built request here —
 * the promise stays pending until a slot frees (promoted in FIFO
 * order by exchange_release) or the parked request dies:
 *
 *   - abort:    signals are poll-based state, so a shared sweep
 *               timer (FETCH_QUEUE_POLL_MS cadence) checks parked
 *               requests; an aborted one is rejected with AbortError
 *   - deadline: the overall FETCH_TIMEOUT_MS budget counts from the
 *               call, not from promotion; a parked request that
 *               outlives it is rejected with TypeError("fetch failed:
 *               request timed out")
 *   - queue full: beyond FETCH_MAX_QUEUED parked requests fetch
 *               rejects with TypeError("fetch failed: too many
 *               concurrent fetches (profile bound)") — the pre-queue
 *               overflow behavior, kept verbatim for callers matching
 *               on it
 *
 * A parked request keeps its promise alive via roots_queue() (the
 * gc_add_roots hook at the top of the file). Resources (cur,
 * reqHeaders, body) are malloc'd copies owned by the entry; on
 * promotion they move into the FetchExchange without copying.
 *
 * There is exactly one sweep ctimer while the queue is non-empty
 * (fetch holds at most 16 more), so the ctimer table (CTIMER_MAX 64)
 * is never the reason a parked request hangs. */
#define FETCH_MAX_QUEUED 64
#define FETCH_QUEUE_POLL_MS 50

typedef struct FetchQueueEntry {
    VM* vm;
    MValue promiseV;       /* pending fetch promise (GC-rooted) */
    MValue signalV;        /* AbortSignal or M_UNDEFINED (GC-rooted) */
    UrlParts* cur;         /* heap copy, owned */
    CPairList* reqHeaders; /* heap copy, owned */
    uint8_t* body;         /* heap copy, owned */
    size_t bodyLen;
    char method[32];
    char hostHeader[312];  /* the lane keeps the original authority; "" = derived */
    int64_t deadline;      /* enqueue + FETCH_TIMEOUT_MS */
    int redirectMode;      /* 0 follow, 1 manual */
} FetchQueueEntry;

static FetchQueueEntry sFetchQueue[FETCH_MAX_QUEUED];
static int gQueueCount;
static int gQueueSweepArmed;

/* bookkeeping only — callers detach resources and settle AFTER removal
 * so re-entrant fetch() calls see a consistent queue */
static void queue_remove_at(int i) {
    for (int j = i; j + 1 < gQueueCount; j++) sFetchQueue[j] = sFetchQueue[j + 1];
    gQueueCount--;
    memset(&sFetchQueue[gQueueCount], 0, sizeof sFetchQueue[0]);
}

static void roots_queue(void) {
    for (int i = 0; i < gQueueCount; i++) {
        if (sFetchQueue[i].promiseV != M_UNDEFINED) gc_mark_v(sFetchQueue[i].promiseV);
        if (sFetchQueue[i].signalV != M_UNDEFINED) gc_mark_v(sFetchQueue[i].signalV);
    }
}

/* M_UNDEFINED when the parked request is alive; otherwise the reason
 * it must die (AbortError, or the overall-deadline timeout) */
static MValue queue_death(FetchQueueEntry* q, int64_t now) {
    if (q->signalV != M_UNDEFINED && aborted_signal(q->signalV))
        return make_reason(q->vm, "AbortError", "The operation was aborted.", NULL);
    if (now > q->deadline)
        return make_reason(q->vm, "TypeError", "fetch failed: request timed out",
                           fetch_errno_code(ETIMEDOUT));
    return M_UNDEFINED;
}

/* detach, remove, settle — promise settles AFTER removal so the
 * reaction may freely call fetch() again */
static void queue_reap(int i, MValue reason) {
    VM* vm = sFetchQueue[i].vm;
    MValue pv = sFetchQueue[i].promiseV;
    UrlParts* cur = sFetchQueue[i].cur;
    CPairList* rh = sFetchQueue[i].reqHeaders;
    uint8_t* body = sFetchQueue[i].body;
    queue_remove_at(i);
    free(cur);
    free(rh);
    free(body);
    if (m_is_promise(pv)) m_promise_settle(vm, m_as_promise(pv), 2, reason);
}

static void queue_sweep(VM* vm, void* ud) {
    (void)vm; (void)ud;
    gQueueSweepArmed = 0;
    int64_t now = mono_ms();
    int i = 0;
    while (i < gQueueCount) {
        MValue reason = queue_death(&sFetchQueue[i], now);
        if (reason == M_UNDEFINED) { i++; continue; }
        queue_reap(i, reason);
    }
    if (gQueueCount > 0) queue_arm_sweep();
}

static void queue_arm_sweep(void) {
    if (gQueueSweepArmed) return;
    /* on failure the parked entries still die by the promotion-time
     * pre-checks; the sweep is only the timely wake-up */
    gQueueSweepArmed = m_ctimer_add(FETCH_QUEUE_POLL_MS, queue_sweep, NULL) >= 0;
}

/* returns QUEUE_FULL (queue bound), QUEUE_OOM (malloc), or QUEUE_OK */
typedef enum { QUEUE_OK = 0, QUEUE_FULL = 1, QUEUE_OOM = 2 } QueuePushResult;

static QueuePushResult queue_push(VM* vm, const char* method, const char* hostHeader,
                                  const UrlParts* cur, CPairList* reqHeaders,
                                  uint8_t* body, size_t bodyLen,
                                  MValue signal, int redirectMode,
                                  MValue* outPromise) {
    if (gQueueCount >= FETCH_MAX_QUEUED) return QUEUE_FULL;
    UrlParts* curCopy = (UrlParts*)malloc(sizeof *curCopy);
    if (!curCopy) return QUEUE_OOM;
    memcpy(curCopy, cur, sizeof *curCopy);
    FetchQueueEntry* q = &sFetchQueue[gQueueCount];
    memset(q, 0, sizeof *q);
    q->vm = vm;
    q->cur = curCopy;
    q->reqHeaders = reqHeaders;   /* ownership moved */
    q->body = body;               /* ownership moved (may be NULL) */
    q->bodyLen = bodyLen;
    q->signalV = signal;
    q->redirectMode = redirectMode;
    q->deadline = mono_ms() + FETCH_TIMEOUT_MS;
    snprintf(q->method, sizeof q->method, "%s", method);
    snprintf(q->hostHeader, sizeof q->hostHeader, "%s", hostHeader);
    MPromise* p = m_promise_new();
    q->promiseV = m_promise_value(p);
    *outPromise = q->promiseV;
    gQueueCount++;
    queue_arm_sweep();
    return QUEUE_OK;
}

/* one freed slot promotes the oldest live parked request; dead parked
 * entries are reaped without consuming the slot */
static void queue_promote(void) {
    int i = 0;
    while (i < gQueueCount) {
        int64_t now = mono_ms();
        MValue reason = queue_death(&sFetchQueue[i], now);
        if (reason != M_UNDEFINED) { queue_reap(i, reason); continue; }
        FetchQueueEntry* q = &sFetchQueue[i];
        FetchExchange* ex = exchange_slot();
        if (!ex) return; /* no free slot — stay parked */
        ex->vm = q->vm;
        ex->promiseV = q->promiseV;
        ex->signalV = q->signalV;
        ex->cur = q->cur;                 /* ownership moved */
        ex->reqHeaders = q->reqHeaders;   /* ownership moved */
        ex->body = q->body;               /* ownership moved */
        ex->bodyLen = q->bodyLen;
        snprintf(ex->method, sizeof ex->method, "%s", q->method);
        memcpy(ex->hostHeader, q->hostHeader, sizeof ex->hostHeader);
        ex->redirectMode = q->redirectMode;
        ex->deadline = q->deadline;       /* 30 s overall counts from the call */
        ex->hop = 0;
        ex->watchdogId = -1;
        intptr_t idx = (intptr_t)(ex - sExchanges);
        int64_t remaining = ex->deadline - mono_ms();
        int wid = m_ctimer_add(remaining > 0 ? remaining : 0, exchange_watchdog, (void*)idx);
        if (wid >= 0) {
            ex->watchdogId = wid;
        } else {
            /* fail closed: a parked request must never hang its caller */
            MValue r2 = make_reason(ex->vm, "TypeError", "fetch failed: network error",
                                    fetch_errno_code(ENOMEM));
            MValue pv = ex->promiseV;
            VM* evm = ex->vm;
            queue_remove_at(i);
            ex->watchdogId = -1;
            if (m_is_promise(pv)) m_promise_settle(evm, m_as_promise(pv), 2, r2);
            exchange_release(ex);   /* frees cur/body/reqHeaders; promotes the next */
            return;
        }
        queue_remove_at(i);
        exchange_begin(ex);
        return;
    }
}

static void exchange_release(FetchExchange* ex) {
    if (ex->watchdogId >= 0) { m_ctimer_cancel(ex->watchdogId); ex->watchdogId = -1; }
    if (ex->fd >= 0) { loop_del(ex->fd); close(ex->fd); ex->fd = -1; }
    exchange_free_parts(ex);
    ex->active = 0;
    ex->promiseV = M_UNDEFINED;
    ex->signalV = M_UNDEFINED;
    queue_promote(); /* a freed slot promotes the oldest parked request */
}

static void exchange_settle_reject(FetchExchange* ex, MValue reason) {
    MValue pv = ex->promiseV;
    VM* vm = ex->vm;
    if (m_is_promise(pv)) m_promise_settle(vm, m_as_promise(pv), 2, reason);
    exchange_release(ex);
}

static void exchange_settle_resolve(FetchExchange* ex, MValue value) {
    MValue pv = ex->promiseV;
    VM* vm = ex->vm;
    if (m_is_promise(pv)) m_promise_settle(vm, m_as_promise(pv), 1, value);
    exchange_release(ex);
}

static const char* fetch_errno_name(int e) {
    switch (e) {
        case ECONNREFUSED: return "ECONNREFUSED";
        case ETIMEDOUT: return "ETIMEDOUT";
        case EHOSTUNREACH: return "EHOSTUNREACH";
        case ENETUNREACH: return "ENETUNREACH";
        case EMSGSIZE: return "EMSGSIZE";
        case ECONNRESET: return "ECONNRESET";
        case ECONNABORTED: return "ECONNABORTED";
        case EPIPE: return "EPIPE";
        case EIO: return "EIO";
        case ENOMEM: return "ENOMEM";
        case EPROTO: return "EPROTO";
        case ENOTCONN: return "ENOTCONN";
        case EADDRNOTAVAIL: return "EADDRNOTAVAIL";
        case EADDRINUSE: return "EADDRINUSE";
        case ENOBUFS: return "ENOBUFS";
        case EINVAL: return "EINVAL";
        default: return NULL;
    }
}
static void exchange_fail_errno(FetchExchange* ex, int ioErrno) {
    char msg[128];
    const char* name = fetch_errno_name(ioErrno);
    if (ioErrno == ETIMEDOUT) snprintf(msg, sizeof msg, "fetch failed: request timed out");
    else if (ioErrno == ECONNREFUSED) snprintf(msg, sizeof msg, "fetch failed: connection refused");
    else if (ioErrno == EHOSTUNREACH) snprintf(msg, sizeof msg, "fetch failed: host unreachable");
    else if (name) snprintf(msg, sizeof msg, "fetch failed: network error (%s)", name);
    else snprintf(msg, sizeof msg, "fetch failed: network error (errno %d)", ioErrno);
    exchange_settle_reject(ex,
        make_reason(ex->vm, "TypeError", msg, fetch_errno_code(ioErrno)));
}

static void exchange_fail_abort(FetchExchange* ex) {
    exchange_settle_reject(ex,
        make_reason(ex->vm, "AbortError", "The operation was aborted.", NULL));
}

static void exchange_watchdog(VM* vm, void* ud) {
    (void)vm;
    intptr_t idx = (intptr_t)ud;
    if (idx < 0 || idx >= FETCH_MAX_EXCHANGES) return;
    FetchExchange* ex = &sExchanges[idx];
    if (!ex->active) return;
    ex->watchdogId = -1; /* the ctimer already fired */
    exchange_fail_errno(ex, ETIMEDOUT);
}

static size_t exchange_build_target(const UrlParts* p, char* out, size_t outLen) {
    if (!p->path[0]) {
        if (outLen < 1) return SIZE_MAX;
        out[0] = '/'; out[1] = '\0';
        return 1;
    }
    if (p->query[0])
        return (size_t)snprintf(out, outLen, "%s?%s", p->path, p->query);
    return (size_t)snprintf(out, outLen, "%s", p->path);
}

/* request head + body into one owned buffer; byte-identical emission to
 * the historical inline builder (Host/Connection/User-Agent/Accept and
 * the content-length + user-header pass-through rules) */
static int exchange_build_send(FetchExchange* ex) {
    const char* host = ex->cur->hostname;
    char target[4200];
    if (exchange_build_target(ex->cur, target, sizeof target) == SIZE_MAX) return -1;

    uint8_t* buf = malloc(16384 + ex->bodyLen + 1);
    if (!buf) return -1;
    int hn = snprintf((char*)buf, 16384, "%s %s HTTP/1.1\r\n", ex->method, target);
    char hostVal[512];
    uint32_t port = ex->cur->port[0] ? (uint32_t)strtoul(ex->cur->port, NULL, 10) : 80;
    if (ex->hostHeader[0]) snprintf(hostVal, sizeof hostVal, "%s", ex->hostHeader);
    else if (port == 80) snprintf(hostVal, sizeof hostVal, "%s", host);
    else snprintf(hostVal, sizeof hostVal, "%s:%u", host, port);
    hn += snprintf((char*)buf + hn, 16384 - (size_t)hn,
                   "Host: %s\r\nConnection: close\r\nUser-Agent: mikro/0.1 (fetch)\r\nAccept: */*\r\n",
                   hostVal);
    int contentLengthSet = 0;
    for (size_t i = 0; i < ex->reqHeaders->len; i++)
        if (strcmp(ex->reqHeaders->items[i].key, "content-length") == 0) contentLengthSet = 1;
    if (ex->bodyLen > 0 && !contentLengthSet)
        hn += snprintf((char*)buf + hn, 16384 - (size_t)hn,
                       "Content-Length: %zu\r\n", ex->bodyLen);
    for (size_t i = 0; i < ex->reqHeaders->len; i++) {
        const char* k = ex->reqHeaders->items[i].key;
        if (strcmp(k, "host") == 0 || strcmp(k, "connection") == 0 ||
            strcmp(k, "content-length") == 0) continue;
        hn += snprintf((char*)buf + hn, 16384 - (size_t)hn,
                       "%s: %s\r\n", k, ex->reqHeaders->items[i].value);
    }
    hn += snprintf((char*)buf + hn, 16384 - (size_t)hn, "\r\n");
    if (hn <= 0 || (size_t)hn >= 16384) { free(buf); return -1; }
    if (ex->bodyLen > 0)
        memcpy(buf + hn, ex->body, ex->bodyLen);
    ex->sendBuf = buf;
    ex->sendLen = (size_t)hn + ex->bodyLen;
    ex->sendOff = 0;
    return 0;
}

static void exchange_enter_read_head(FetchExchange* ex) {
    free(ex->sendBuf); ex->sendBuf = NULL; ex->sendLen = ex->sendOff = 0;
    ex->raw = malloc(FETCH_HEADER_MAX + 1);
    if (!ex->raw) { exchange_fail_errno(ex, ENOMEM); return; }
    ex->rawLen = 0;
    ex->rawCap = FETCH_HEADER_MAX + 1;
    ex->phase = EX_READ_HEAD;
    if (loop_mod(ex->fd, MIKRO_POLL_READ) != 0)
        exchange_fail_errno(ex, EIO);
}

static void exchange_send_try(FetchExchange* ex) {
    for (;;) {
        if (ex->sendOff >= ex->sendLen) { exchange_enter_read_head(ex); return; }
        ssize_t n = send(ex->fd, ex->sendBuf + ex->sendOff,
                         ex->sendLen - ex->sendOff, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            exchange_fail_errno(ex, errno);
            return;
        }
        if (n == 0) { exchange_fail_errno(ex, EPIPE); return; }
        ex->sendOff += (size_t)n;
    }
}

static void exchange_conn_ready(FetchExchange* ex) {
    if (mono_ms() > ex->deadline) { exchange_fail_errno(ex, ETIMEDOUT); return; }
    if (ex->signalV != M_UNDEFINED && aborted_signal(ex->signalV)) { exchange_fail_abort(ex); return; }
    int soerr = 0;
    socklen_t sl = sizeof soerr;
    if (getsockopt(ex->fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) != 0 || soerr != 0) {
        exchange_fail_errno(ex, soerr ? soerr : ECONNREFUSED);
        return;
    }
    if (exchange_build_send(ex) != 0) { exchange_fail_errno(ex, ENOMEM); return; }
    ex->phase = EX_SEND;
    exchange_send_try(ex);
}

/* create the socket, issue the (non-blocking) connect; on immediate
 * success hands straight to the send path. Failure settles the pending
 * promise — the caller never observes a half-open exchange. */
static void exchange_begin(FetchExchange* ex) {
    const char* host = ex->cur->hostname;
    if (strcmp(host, "localhost") == 0) host = "127.0.0.1";
    struct in_addr addr;
    if (inet_pton(AF_INET, host, &addr) != 1) { exchange_fail_errno(ex, EHOSTUNREACH); return; }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { exchange_fail_errno(ex, errno); return; }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        close(fd);
        exchange_fail_errno(ex, errno);
        return;
    }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(ex->cur->port[0] ? (uint16_t)strtoul(ex->cur->port, NULL, 10) : 80);
    sa.sin_addr = addr;
    int cr = connect(fd, (struct sockaddr*)&sa, sizeof sa);
    if (cr != 0 && errno != EINPROGRESS) {
        int e = errno;
        close(fd);
        exchange_fail_errno(ex, e);
        return;
    }
    ex->fd = fd;
    if (loop_add(fd, MIKRO_POLL_WRITE) != 0) {
        ex->fd = -1; /* release owns no fd now */
        close(fd);
        exchange_fail_errno(ex, EIO);
        return;
    }
    if (cr == 0) { exchange_conn_ready(ex); return; }
    ex->phase = EX_CONNECT;
}

/* the head is complete at separator `sep` — parse it, compute framing
 * (byte-identical rules to the buffered path), and either hand off to
 * the streaming tier (final hop) or drain a redirect hop */
static void exchange_head_ready(VM* vm, FetchExchange* ex, size_t sep) {
    FetchResponse resp;
    memset(&resp, 0, sizeof resp);
    if (parse_head(ex->raw, sep + 2, &resp) != 0) {
        exchange_fail_errno(ex, EPROTO);
        return;
    }
    const char* te = pairs_get(&resp.headers, "transfer-encoding");
    const char* cl = pairs_get(&resp.headers, "content-length");
    int bodiless = (resp.status >= 100 && resp.status < 200) ||
                   resp.status == 204 || resp.status == 304;
    size_t rawLen = ex->rawLen;
    int framing = 0;       /* 0 = content-length law, 1 = chunked, 2 = eof */
    size_t contentLen = 0;
    if (bodiless) framing = 0;
    else if (te && te_has_chunked(te)) framing = 1;
    else if (cl) { framing = 0; contentLen = (size_t)strtoul(cl, NULL, 10); }
    else if (te) {
        /* a coding we did not ask for and cannot decode — do not guess */
        response_free(&resp);
        free(ex->raw); ex->raw = NULL;
        int fd0 = ex->fd; ex->fd = -1;
        if (fd0 >= 0) close(fd0);
        exchange_settle_reject(ex,
            make_reason(vm, "TypeError", "fetch failed: transfer-encoding not supported", NULL));
        return;
    }
    else framing = 2;

    int isRedirect = resp.status == 301 || resp.status == 302 ||
                     resp.status == 303 || resp.status == 307 ||
                     resp.status == 308;
    const char* location = pairs_get(&resp.headers, "location");
    if (isRedirect && location && ex->redirectMode == 0) {
        if (ex->hop + 1 >= FETCH_MAX_REDIRECT) {
            response_free(&resp);
            free(ex->raw); ex->raw = NULL;
            int fd = ex->fd; ex->fd = -1;
            if (fd >= 0) close(fd);
            exchange_settle_reject(ex,
                make_reason(vm, "TypeError", "fetch failed: too many redirects", NULL));
            return;
        }
        /* keep the Location (bounded; strip CR/LF defensively) */
        size_t li = strlen(location), w = 0;
        for (size_t i = 0; i < li && w + 1 < sizeof ex->location; i++) {
            char c = location[i];
            if (c == '\r' || c == '\n') continue;
            ex->location[w++] = c;
        }
        ex->location[w] = '\0';
        ex->redirectStatus = resp.status;
        response_free(&resp);
        size_t keep = rawLen - (sep + 4);
        uint8_t* leftover = malloc(keep ? keep : 1);
        if (!leftover) { exchange_fail_errno(ex, ENOMEM); return; }
        if (keep) memcpy(leftover, ex->raw + sep + 4, keep);
        int fd = ex->fd; ex->fd = -1;   /* the body tier owns it now */
        free(ex->raw); ex->raw = NULL; ex->rawLen = ex->rawCap = 0;
        if (bodiless) {
            free(leftover);
            if (fd >= 0) close(fd);
            exchange_discard_done(vm, (int)(ex - sExchanges));
            return;
        }
        /* register the fd with the body tier in discard mode; the
         * streaming dispatch drains it and calls exchange_discard_done */
        body_begin_discard(vm, framing, contentLen, fd,
                           leftover, keep,
                           (int)(ex - sExchanges));
        return;
    }

    /* final hop — node's settle-at-head law: hand the body to the
     * streaming tier, settle the promise with the Response now */
    size_t keep = rawLen - (sep + 4);
    uint8_t* leftover = malloc(keep ? keep : 1);
    if (!leftover) { response_free(&resp); exchange_fail_errno(ex, ENOMEM); return; }
    if (keep) memcpy(leftover, ex->raw + sep + 4, keep);
    int fd = ex->fd; ex->fd = -1;
    free(ex->raw); ex->raw = NULL; ex->rawLen = ex->rawCap = 0;
    if (bodiless) {
        free(leftover);
        if (fd >= 0) close(fd);
        leftover = NULL; keep = 0; fd = -1;
    }
    MValue resVal;
    int brc = body_begin(vm, &resp, framing, contentLen, fd, leftover, keep, &resVal);
    response_free(&resp);
    if (brc != 0) {
        exchange_settle_reject(ex,
            make_reason(vm, "TypeError",
                        "fetch failed: too many concurrent bodies (profile bound)", NULL));
        return;
    }
    exchange_settle_resolve(ex, resVal);
}

static void exchange_on_read(FetchExchange* ex) {
    if (mono_ms() > ex->deadline) { exchange_fail_errno(ex, ETIMEDOUT); return; }
    if (ex->signalV != M_UNDEFINED && aborted_signal(ex->signalV)) { exchange_fail_abort(ex); return; }
    ssize_t got = recv(ex->fd, ex->raw + ex->rawLen,
                       ex->rawCap - ex->rawLen, 0);
    if (got < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return;
        exchange_fail_errno(ex, errno);
        return;
    }
    if (got == 0) { exchange_fail_errno(ex, EPROTO); return; } /* EOF before head */
    ex->rawLen += (size_t)got;
    /* the boundary check must run before the cap: a single read may
     * carry headers plus a full segment of body (TLS records arrive at
     * 16 KiB), and the head parser already hands leftover body bytes to
     * the streaming tier. The cap only bounds an unbounded head. */
    size_t sep = find_head_end(ex->raw, ex->rawLen);
    if (sep != SIZE_MAX) { exchange_head_ready(ex->vm, ex, sep); return; }
    if (ex->rawLen > FETCH_HEADER_MAX) { exchange_fail_errno(ex, EMSGSIZE); return; }
}

/* fd demux entry (net.c's unknown-fd branch) */
void m_fetch_exchange_ready(VM* vm, int fd, int revents) {
    (void)vm;
    for (int i = 0; i < FETCH_MAX_EXCHANGES; i++) {
        FetchExchange* ex = &sExchanges[i];
        if (!ex->active || ex->fd != fd) continue;
        if (ex->phase == EX_READ_HEAD) {
            if (revents & MIKRO_POLL_READ) exchange_on_read(ex);
            return;
        }
        if (revents & MIKRO_POLL_WRITE) {
            if (ex->phase == EX_CONNECT) exchange_conn_ready(ex);
            else exchange_send_try(ex);
            return;
        }
        if (mono_ms() > ex->deadline) { exchange_fail_errno(ex, ETIMEDOUT); return; }
        return;
    }
}

/* redirect-hop drain completion — resolve the next hop and resume.
 * Runs at body-drain time; mutates ex and re-enters exchange_begin. */
/* scheme + host + effective port — the origin for credential-strip
 * purposes. https hosts mapped to the same loopback forwarder compare
 * equal (the operator owns that wildcard mapping); plain http hosts
 * compare honestly across hops */
static int origin_same(const UrlParts* a, const UrlParts* b) {
    if (strcmp(a->scheme, b->scheme) != 0) return 0;
    if (strcmp(a->hostname, b->hostname) != 0) return 0;
    uint32_t pa = a->port[0] ? (uint32_t)strtoul(a->port, NULL, 10)
        : (strcmp(a->scheme, "https") == 0 ? 443 : 80);
    uint32_t pb = b->port[0] ? (uint32_t)strtoul(b->port, NULL, 10)
        : (strcmp(b->scheme, "https") == 0 ? 443 : 80);
    return pa == pb;
}

static void strip_origin_bound_headers(CPairList* reqHeaders) {
    static const char* drop[] = {
        "authorization", "proxy-authorization", "cookie", "cookie2",
    };
    size_t w = 0;
    for (size_t i = 0; i < reqHeaders->len; i++) {
        const char* k = reqHeaders->items[i].key;
        int dropIt = 0;
        for (size_t d = 0; d < sizeof drop / sizeof drop[0]; d++)
            if (strcmp(k, drop[d]) == 0) { dropIt = 1; break; }
        if (dropIt) continue;
        if (w != i) reqHeaders->items[w] = reqHeaders->items[i];
        w++;
    }
    reqHeaders->len = w;
}

static void exchange_discard_done(VM* vm, int exIdx0) {
    if (exIdx0 < 0 || exIdx0 >= FETCH_MAX_EXCHANGES) return;
    FetchExchange* ex = &sExchanges[exIdx0];
    if (!ex->active) return;
    int status = ex->redirectStatus;
    const char* location = ex->location;

    UrlParts next;
    memset(&next, 0, sizeof next);
    if (location[0] == 'h') {           /* scheme-absolute */
        if (m_url_parse_absolute(location, (size_t)strlen(location), &next) != 0) {
            exchange_settle_reject(ex,
                make_reason(vm, "TypeError", "fetch failed: invalid redirect URL", NULL));
            return;
        }
    } else if (location[0] == '/') {    /* absolute path */
        next = *ex->cur;
        size_t li = strlen(location), q = 0;
        while (q < li && location[q] != '?') q++;
        if (q < sizeof next.path) { memcpy(next.path, location, q); next.path[q] = '\0'; }
        if (q < li) {
            size_t ql = li - q - 1;
            if (ql < sizeof next.query) { memcpy(next.query, location + q + 1, ql); next.query[ql] = '\0'; }
        } else next.query[0] = '\0';
    } else {                            /* path-relative (RFC 3986 §5.2 merge) */
        next = *ex->cur;
        const char* basePath = ex->cur->path[0] ? ex->cur->path : "/";
        size_t slash = strlen(basePath);
        while (slash > 0 && basePath[slash - 1] != '/') slash--;
        char merged[4104];
        size_t bl = slash, ll = strlen(location);
        if (bl + ll >= sizeof merged) {
            exchange_settle_reject(ex,
                make_reason(vm, "TypeError", "fetch failed: redirect URL too long", NULL));
            return;
        }
        memcpy(merged, basePath, bl);
        memcpy(merged + bl, location, ll);
        merged[bl + ll] = '\0';
        size_t q = 0;
        while (q < bl + ll && merged[q] != '?') q++;
        if (q < sizeof next.path) { memcpy(next.path, merged, q); next.path[q] = '\0'; }
        if (q < bl + ll) {
            size_t ql = bl + ll - q - 1;
            if (ql < sizeof next.query) { memcpy(next.query, merged + q + 1, ql); next.query[ql] = '\0'; }
        } else next.query[0] = '\0';
    }

    if (strcmp(next.scheme, "http") != 0) {
        if (strcmp(next.scheme, "https") == 0) {
            char laneErr[1024];
            if (lane_apply(&next, ex->hostHeader, laneErr) < 0) {
                exchange_settle_reject(ex, make_reason(vm, "TypeError", laneErr, NULL));
                return;
            }
        } else {
            exchange_settle_reject(ex,
                make_reason(vm, "TypeError", "fetch failed: redirect to non-http URL", NULL));
            return;
        }
    } else if (location[0] == 'h') {
        /* a fresh plain-http authority: Host follows the new URL again */
        ex->hostHeader[0] = '\0';
    }

    /* 303 (and 301/302 against POST) rewrite to GET, drop body/headers */
    int rewriteGet = status == 303 ||
        ((status == 301 || status == 302) && strcasecmp(ex->method, "POST") == 0);
    if (rewriteGet) {
        strcpy(ex->method, "GET");
        free(ex->body); ex->body = NULL; ex->bodyLen = 0;
        CPairList kept;
        memset(&kept, 0, sizeof kept);
        for (size_t i = 0; i < ex->reqHeaders->len; i++) {
            const char* k = ex->reqHeaders->items[i].key;
            if (strcmp(k, "content-length") == 0 ||
                strcmp(k, "content-type") == 0) continue;
            pairs_add(&kept, k, ex->reqHeaders->items[i].value);
        }
        *ex->reqHeaders = kept;
    }

    if (!origin_same(ex->cur, &next))
        strip_origin_bound_headers(ex->reqHeaders);

    *ex->cur = next;   /* fixed-size struct assignment */
    ex->hop += 1;
    exchange_begin(ex);
}

static void exchange_discard_failed(VM* vm, int exIdx0, const char* msg) {
    if (exIdx0 < 0 || exIdx0 >= FETCH_MAX_EXCHANGES) return;
    FetchExchange* ex = &sExchanges[exIdx0];
    if (!ex->active) return;
    /* node's law: a dead redirect body fails the fetch */
    exchange_settle_reject(ex, make_reason(vm, "TypeError", msg, NULL));
}

/* ───────────────────── JS-facing response ───────────────────── */

/* the streaming consumption core: one face per body (reader-lock),
 * promised on completion — node's response-body law .
 * Responses still carrying the legacy hidden bd (none ship today,
 * the path is belt-and-suspenders) keep the synchronous return. */
static MValue response_body_face(VM* vm, MValue thisv, const char* who,
                                 int isJson, int isBytes) {
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "Response.prototype.%s called on a non-Response", who);
    MObject* self = m_as_obj(thisv);
    MValue biv = m_object_get(self, hidden_key("bi"));
    if (!m_is_number(biv)) {
        /* the completed-body stash: the bytes live JS-side in a Buffer;
         * the C slot is already back in the pool. Bytes are re-minted as
         * a UTF-8 string so .text()/.json() see exactly what the streaming
         * path settles (mikro law, unit-per-byte wire bytes). */
        MValue bd = m_object_get(self, hidden_key("bd"));
        if (!m_is_buffer(bd))
            m_throw_named(vm, "TypeError", "Response body is missing");
        /* the reader lock, shared with the iterator face (res is the
         * meeting point of both faces) */
        MValue lk = m_object_get(self, hidden_key("lk"));
        if (m_is_number(lk) && (int)m_as_double(lk) == 1)
            m_throw_named(vm, "TypeError",
                          "Response body is already consumed by an iterator (the reader lock)");
        m_object_set(self, hidden_key("lk"), m_number_value(2));
        MBuffer* bb = m_as_buffer(bd);
        uint32_t n = bb->data->len;
        uint8_t* bytes = malloc(n ? n : 1);
        if (!bytes) m_fatal("out of memory");
        for (uint32_t i = 0; i < n; i++) bytes[i] = (uint8_t)bb->data->units[i];
        /* the completed-body face settles a promise with exactly the
         * streaming path's shape — callers get a real Promise in both
         * branches (node's body-face law: .text()/.json()/.arrayBuffer()
         * are always promise-returning) */
        MPromise* p = m_promise_new();
        MValue pv = m_promise_value(p);
        MValue val;
        if (isBytes) {
            val = body_slice_value(bytes, n);
        } else {
            val = body_text_value(bytes, n);
            if (isJson) val = body_json_or_keep(vm, val);
        }
        free(bytes);
        m_promise_settle(vm, p, 1, val);
        return pv;
    }
    FetchBody* b = &sBodies[(int)m_as_double(biv)];
    if (!b->active && !b->done)
        m_throw_named(vm, "TypeError",
                      "Response body is unusable (the connection reset or overflowed)");
    if (b->iterated == 1)
        m_throw_named(vm, "TypeError",
                      "Response body is already consumed by an iterator (the reader lock)");
    b->iterated = 2;
    m_object_set(self, hidden_key("lk"), m_number_value(2)); /* shared reader lock — the stash serves late faces */
    b->textIsJson = isJson;
    b->textIsBytes = isBytes;
    MPromise* p = m_promise_new();
    MValue pv = m_promise_value(p);
    if (b->done) {
        MValue val;
        if (isBytes) val = body_slice_value(b->acc, b->accLen);
        else {
            val = body_text_value(b->acc, b->accLen);
            if (isJson) val = body_json_or_keep(vm, val);
        }
        m_promise_settle(vm, p, 1, val);
        body_slot_release(b);
        return pv;
    }
    if (b->textPending != M_UNDEFINED)
        m_throw_named(vm, "TypeError",
                      "Response body already has a pending text()/json()/arrayBuffer()");
    b->textPending = pv;
    return pv;
}

static MValue native_response_text(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    return response_body_face(vm, thisv, "text", 0, 0);
}

static MValue native_response_json(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    /* JSON.parse of the consumed body — composed at completion */
    return response_body_face(vm, thisv, "json", 1, 0);
}

static MValue native_response_array_buffer(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    /* the consumed body as a byte string Buffer — unit-per-byte */
    return response_body_face(vm, thisv, "arrayBuffer", 0, 1);
}

static const MNativeEntry kResponseMethodsNatives[] = {
    {"text", native_response_text},
    {"json", native_response_json},
    {"arrayBuffer", native_response_array_buffer},
};

/* — the res.body iterator natives (MREG_BODY_METHODS; the body object
 * is its own iterator — single consumer, node's reader-lock law) — */
static MValue native_body_async_iterator(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "body is not iterable");
    return thisv;
}

static MValue native_body_next(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "body.next called on an incompatible receiver");
    MObject* o = m_as_obj(thisv);
    MValue bd = m_object_get(o, hidden_key("bd"));
    if (m_is_buffer(bd)) {
        /* the completed-stash body: deliver the remaining bytes as one
         * chunk, then done — no C slot involved. The reader lock is
         * shared with the text faces via the response's "lk". */
        MValue resv = m_object_get(o, hidden_key("res"));
        if (m_is_obj(resv)) {
            MObject* r = m_as_obj(resv);
            MValue lk = m_object_get(r, hidden_key("lk"));
            if (m_is_number(lk) && (int)m_as_double(lk) == 2)
                m_throw_named(vm, "TypeError",
                    "Response body already consumed by text()/json()/arrayBuffer() (the reader lock)");
            m_object_set(r, hidden_key("lk"), m_number_value(1));
        }
        MBuffer* bb = m_as_buffer(bd);
        uint32_t len = bb->data->len;
        MValue offv = m_object_get(o, hidden_key("bdOff"));
        uint32_t off = m_is_number(offv) ? (uint32_t)m_as_double(offv) : 0;
        MPromise* p = m_promise_new();
        MValue pv = m_promise_value(p);
        if (off < len) {
            size_t n = len - off;
            uint8_t* tmp = malloc(n);
            if (!tmp) m_fatal("out of memory");
            for (uint32_t i = 0; i < n; i++) tmp[i] = (uint8_t)bb->data->units[off + i];
            MValue chunk = body_slice_value(tmp, n);  /* fresh Buffer, byte units */
            free(tmp);
            m_object_set(o, hidden_key("bdOff"), m_number_value((double)len));
            m_promise_settle(vm, p, 1, body_result_object(vm, 0, chunk));
        } else {
            m_promise_settle(vm, p, 1, body_result_object(vm, 1, M_UNDEFINED));
        }
        return pv;
    }
    MValue sv = m_object_get(o, hidden_key("b"));
    if (!m_is_number(sv))
        m_throw_named(vm, "TypeError", "body.next called on an incompatible receiver");
    FetchBody* b = &sBodies[(int)m_as_double(sv)];
    if (!b->active && !b->done)
        m_throw_named(vm, "TypeError",
                      "Response body is unusable (the connection reset or overflowed)");
    if (b->iterated == 2)
        m_throw_named(vm, "TypeError",
                      "Response body already consumed by text()/json()/arrayBuffer() (the reader lock)");
    b->iterated = 1;
    {
        MValue resv = m_object_get(o, hidden_key("res"));
        if (m_is_obj(resv)) m_object_set(m_as_obj(resv), hidden_key("lk"), m_number_value(1));
    }
    MPromise* p = m_promise_new();
    MValue pv = m_promise_value(p);
    if (b->done) {
        if (b->accLen > b->iterDelivered) {
            size_t n = b->accLen - b->iterDelivered;
            MValue chunk = body_slice_value(b->acc + b->iterDelivered, n);
            b->iterDelivered = b->accLen;
            m_promise_settle(vm, p, 1, body_result_object(vm, 0, chunk));
        } else {
            m_promise_settle(vm, p, 1, body_result_object(vm, 1, M_UNDEFINED));
            body_slot_release(b);
        }
        return pv;
    }
    if (b->accLen > b->iterDelivered) {
        size_t n = b->accLen - b->iterDelivered;
        MValue chunk = body_slice_value(b->acc + b->iterDelivered, n);
        b->iterDelivered = b->accLen;
        m_promise_settle(vm, p, 1, body_result_object(vm, 0, chunk));
        return pv;
    }
    if (b->iterPending != M_UNDEFINED)
        m_throw_named(vm, "TypeError",
                      "Response body already has a pending next() (single consumer)");
    b->iterPending = pv;
    return pv;
}

static const MNativeEntry kBodyMethodsNatives[] = {
    {"asyncIterator", native_body_async_iterator},
    {"next", native_body_next},
};
const MNativeEntry* m_body_methods_natives(uint32_t* count) {
    *count = sizeof kBodyMethodsNatives / sizeof kBodyMethodsNatives[0];
    return kBodyMethodsNatives;
}
const MNativeEntry* m_response_methods_natives(uint32_t* count) {
    *count = sizeof kResponseMethodsNatives / sizeof kResponseMethodsNatives[0];
    return kResponseMethodsNatives;
}

/* ───────────────────── Headers natives ───────────────────── */

static int headers_this(VM* vm, MValue thisv) {
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "Headers method called on an incompatible receiver");
    if (m_as_obj(thisv)->proto != sHeadersProto)
        m_throw_named(vm, "TypeError", "Headers method called on an incompatible receiver");
    return 1;
}

static MValue native_headers_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    MValue fresh = headers_make_empty();
    MObject* target;
    if (m_is_obj(thisv)) {
        /* OP_NEW path: the caller's fresh instance is `thisv`; give it
         * its own (empty) list and fill that */
        target = m_as_obj(thisv);
        m_object_set(target, H_LIST, m_arr_value(m_array_new()));
    } else {
        target = m_as_obj(fresh);
    }
    if (argc >= 1 && m_is_obj(args[0])) {
        MObject* init = m_as_obj(args[0]);
        if (init->proto == sHeadersProto) {
            MArray* src = headers_list(init);
            MArray* dst = headers_list(target);
            for (uint32_t i = 0; src && i < src->len; i++)
                m_array_set(dst, dst->len, src->items[i]);
        } else {
            for (uint32_t i = 0; i < init->count; i++) {
                MValue k = init->props[i].key;
                if (!m_is_string(k)) continue;
                MString* ks = (MString*)m_as_ptr(k);
                if (ks->len > 0 && ks->units[0] == 0x01) continue;
                MValue v = init->props[i].val;
                char vbuf[2048];
                int vh3 = 0;
                char* vs = wire_view(m_is_string(v) ? (MString*)m_as_ptr(v)
                                                    : m_value_string(v),
                                     vbuf, sizeof vbuf, &vh3);
                char kbuf2[128];
                int kh3 = 0;
                char* kn2 = wire_view(ks, kbuf2, sizeof kbuf2, &kh3);
                headers_set_lower(target, kn2, strlen(kn2), vs, vm);
                if (kh3) free(kn2);
                if (vh3) free(vs);
            }
        }
    }
    return m_is_obj(thisv) ? thisv : fresh;
}

static MValue native_headers_set(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    headers_this(vm, thisv);
    if (argc < 2)
        m_throw_named(vm, "TypeError", "Headers.prototype.set requires (name, value)");
    if (!m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "Headers name must be a string");
    MString* name = (MString*)m_as_ptr(args[0]);
    char vbuf3[2048];
    int vh4 = 0;
    char* vs = wire_view(m_is_string(args[1]) ? (MString*)m_as_ptr(args[1])
                                              : m_value_string(args[1]),
                         vbuf3, sizeof vbuf3, &vh4);
    char kbuf3[128];
    int kh4 = 0;
    char* kn3 = wire_view(name, kbuf3, sizeof kbuf3, &kh4);
    headers_set_lower(m_as_obj(thisv), kn3, strlen(kn3), vs, vm);
    if (kh4) free(kn3);
    if (vh4) free(vs);
    return M_UNDEFINED;
}

static MValue native_headers_get(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    headers_this(vm, thisv);
    if (argc < 1 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "Headers.prototype.get requires a name");
    MString* name = (MString*)m_as_ptr(args[0]);
    char lower[128];
    char ksrc3[128];
    int kh5 = 0;
    char* kv3 = wire_view(name, ksrc3, sizeof ksrc3, &kh5);
    str_lower(lower, sizeof lower, kv3, strlen(kv3));
    if (kh5) free(kv3);
    const char* v = headers_get_lower(m_as_obj(thisv), lower);
    return v ? m_ptr_value(m_string_new(v, (uint32_t)strlen(v))) : M_NULL;
}

static const MNativeEntry kHeadersCtorNatives[] = {
    {"Headers", native_headers_ctor},
};
static const MNativeEntry kHeadersMethodsNatives[] = {
    {"set", native_headers_set},
    {"get", native_headers_get},
};
const MNativeEntry* m_headers_ctor_natives(uint32_t* count) {
    *count = sizeof kHeadersCtorNatives / sizeof kHeadersCtorNatives[0];
    return kHeadersCtorNatives;
}
const MNativeEntry* m_headers_methods_natives(uint32_t* count) {
    *count = sizeof kHeadersMethodsNatives / sizeof kHeadersMethodsNatives[0];
    return kHeadersMethodsNatives;
}

/* ───────────────────── AbortController ───────────────────── */

static MValue native_controller_abort(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_obj(thisv) || m_as_obj(thisv)->proto != sControllerProto)
        m_throw_named(vm, "TypeError", "AbortController.prototype.abort called on an incompatible receiver");
    MObject* ctrl = m_as_obj(thisv);
    MValue sig = m_object_get(ctrl, value_key("signal"));
    if (m_is_obj(sig))
        m_object_set(m_as_obj(sig), value_key("aborted"), M_TRUE);
    return M_UNDEFINED;
}

static const MNativeEntry kControllerMethodsNatives[] = {
    {"abort", native_controller_abort},
};
const MNativeEntry* m_controller_methods_natives(uint32_t* count) {
    *count = sizeof kControllerMethodsNatives / sizeof kControllerMethodsNatives[0];
    return kControllerMethodsNatives;
}

static MValue native_controller_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc; (void)vm;
    MObject* signal = m_object_new();
    signal->proto = sSignalProto;
    m_object_set(signal, value_key("aborted"), M_FALSE);
    if (m_is_obj(thisv)) {             /* OP_NEW path */
        m_object_set(m_as_obj(thisv), value_key("signal"),
                     m_obj_value(signal));
        return thisv;
    }
    MObject* ctrl = m_object_new();
    ctrl->proto = sControllerProto;
    m_object_set(ctrl, value_key("signal"), m_obj_value(signal));
    return m_obj_value(ctrl);
}
static const MNativeEntry kControllerCtorNatives[] = {
    {"AbortController", native_controller_ctor},
};
const MNativeEntry* m_controller_ctor_natives(uint32_t* count) {
    *count = sizeof kControllerCtorNatives / sizeof kControllerCtorNatives[0];
    return kControllerCtorNatives;
}

/* ───────────────────── AbortSignal ───────────────────── */
/* Node parity in the Mikro slice: the AbortSignal name is a real global
 * whose instances are exactly the signals AbortController mints (so
 * `signal instanceof AbortSignal` holds everywhere). `new AbortSignal()`
 * is node's "Illegal constructor" TypeError. Statics: abort() (a fresh
 * already-aborted signal) and timeout(ms) (a signal the internal one-shot
 * timer flips; fetch treats abort as a boolean — reason is not modeled).
 * No events yet: signals carry state, not listeners. */

static MValue mint_signal(VM* vm, int aborted) {
    (void)vm;
    MObject* s = m_object_new();
    s->proto = sSignalProto;
    m_object_set(s, value_key("aborted"), aborted ? M_TRUE : M_FALSE);
    return m_obj_value(s);
}

static MValue native_signal_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    m_throw_named(vm, "TypeError", "Illegal constructor");
    return M_UNDEFINED; /* unreachable */
}

static MValue native_signal_abort(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv; (void)args; (void)argc;
    return mint_signal(vm, 1);
}

static MValue native_signal_timeout(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 1)
        m_throw_named(vm, "TypeError",
                      "AbortSignal.timeout: expected delay in milliseconds");
    double ms = m_to_number_value(vm, args[0]);
    if (isnan(ms) || ms < 0) ms = 0;
    MValue sig = mint_signal(vm, 0);
    uint32_t off = m_registry_offset(MREG_SIGNAL_INTERNAL, 0);
    m_timer_register_native_once(vm, ms, m_native_fn_at(vm, off), sig);
    return sig;
}

/* the one-shot timer body: flip the carried signal's aborted flag, then
 * fail any in-flight exchange bound to it — the poll-based abort check
 * only observes loop activity, so a silent peer would otherwise hold
 * the socket open until the 30 s watchdog */
static MValue native_signal_timeout_fire(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc < 1 || !m_is_obj(args[0])) return M_UNDEFINED;
    m_object_set(m_as_obj(args[0]), value_key("aborted"), M_TRUE);
    for (uint32_t i = 0; i < FETCH_MAX_EXCHANGES; i++) {
        FetchExchange* ex = &sExchanges[i];
        if (ex->active && ex->signalV != M_UNDEFINED && ex->signalV == args[0])
            exchange_fail_abort(ex);
    }
    return M_UNDEFINED;
}

static const MNativeEntry kSignalCtorNatives[] = {
    {"AbortSignal", native_signal_ctor},
};
const MNativeEntry* m_signal_ctor_natives(uint32_t* count) {
    *count = sizeof kSignalCtorNatives / sizeof kSignalCtorNatives[0];
    return kSignalCtorNatives;
}
static const MNativeEntry kSignalStaticsNatives[] = {
    {"abort", native_signal_abort},
    {"timeout", native_signal_timeout},
};
const MNativeEntry* m_signal_statics_natives(uint32_t* count) {
    *count = sizeof kSignalStaticsNatives / sizeof kSignalStaticsNatives[0];
    return kSignalStaticsNatives;
}
static const MNativeEntry kSignalInternalNatives[] = {
    {"timeoutFire", native_signal_timeout_fire},
};
const MNativeEntry* m_signal_internal_natives(uint32_t* count) {
    *count = sizeof kSignalInternalNatives / sizeof kSignalInternalNatives[0];
    return kSignalInternalNatives;
}

/* ───────────────────── fetch itself ───────────────────── */

/* fetch's rejections are real error instances: m_error_value links the
 * Error-family prototype chain, so `e instanceof TypeError` holds for
 * rejection reasons exactly as it does for sync throws. A plain shape
 * mint carried name/message but no identity. */
static MValue make_reason(VM* vm, const char* name, const char* message,
                          const char* code) {
    MValue v = m_error_value(vm, name, message);
    if (code)
        m_object_set(m_as_obj(v), value_key("code"),
                     m_ptr_value(m_string_new(code, (uint32_t)strlen(code))));
    return v;
}

static MValue promise_rejected(VM* vm, MValue reason) {
    MPromise* p = m_promise_new();
    m_promise_settle(vm, p, 2, reason);
    return m_promise_value(p);
}

static const char* fetch_errno_code(int e) {
    const char* name = fetch_errno_name(e);
    if (name) return name;
    return "ECONNRESET";
}

static int aborted_signal(MValue signal) {
    if (!m_is_obj(signal)) return 0;
    MValue a = m_object_get(m_as_obj(signal), value_key("aborted"));
    return a == M_TRUE || m_truthy(a);
}

static MValue body_result_object(VM* vm, int done, MValue value) {
    (void)vm;
    MObject* o = m_object_new();
    m_object_set(o, value_key("done"), done ? M_TRUE : M_FALSE);
    m_object_set(o, value_key("value"), value);
    return m_obj_value(o);
}

/* the discard variant — redirect-hop bodies never surface to JS.
 * On slot exhaustion the drain is skipped (fd closed, hop proceeds) —
 * drains are best-effort; the redirect must not depend on the drain. */
static void body_begin_discard(VM* vm, int framing, size_t contentLen,
                               int fd, uint8_t* raw, size_t rawLen,
                               int exchangeSlot) {
    int slot = -1;
    for (int i = 0; i < FETCH_MAX_BODIES; i++)
        if (!sBodies[i].active) { slot = i; break; }
    if (slot < 0) {
        if (fd >= 0) close(fd);
        free(raw);
        exchange_discard_done(vm, exchangeSlot);
        return;
    }
    FetchBody* b = &sBodies[slot];
    memset(b, 0, sizeof *b);
    b->active = 1;
    b->fd = fd;
    b->framing = framing;
    b->contentLen = contentLen;
    b->responseV = M_UNDEFINED;
    b->iterPending = M_UNDEFINED;
    b->textPending = M_UNDEFINED;
    b->raw = raw;
    b->rawLen = rawLen;
    /* the leftover allocation is exactly rawLen bytes (or 1 when
     * rawLen == 0); rawCap must not over-declare it — the streaming
     * memcpy grows from here, and headroom lives in the realloc
     * branch, not in the handoff */
    b->rawCap = rawLen ? rawLen : 1;
    b->acc = NULL;
    b->accLen = b->accCap = 0;
    b->iterDelivered = 0;
    b->discard = 1;
    b->exchangeSlot = exchangeSlot + 1;
    /* seed from pre-arrival bytes */
    if (framing == 0) body_parse_cl(vm, b);      /* may complete inline */
    else if (framing == 1) body_parse_chunked(vm, b);
    else if (rawLen) { body_take(vm, b, b->raw, b->rawLen); b->rawLen = 0; }
    if (!b->done && b->fd >= 0)
        loop_add(b->fd, MIKRO_POLL_READ);
    if (b->done && b->fd >= 0) { loop_del(b->fd); close(b->fd); b->fd = -1; }
}

/* the streaming response ctor. The FetchBody slot owns the
 * fd + framing state; the JS Response carries the head faces and the
 * async-iterable `body`. The body object is its own async iterator
 * (single consumer — node's reader-lock law). */
static int body_begin(VM* vm, FetchResponse* resp, int framing,
                      size_t contentLen, int64_t fd,
                      uint8_t* raw, size_t rawLen, MValue* outRes) {
    int slot = -1;
    for (int i = 0; i < FETCH_MAX_BODIES; i++)
        if (!sBodies[i].active) { slot = i; break; }
    if (slot < 0) {
        close((int)fd);
        free(raw);
        /* overflow is the caller's rejection to settle (the exchange
         * promise carries the user's handler). Minting a rejected
         * promise here would be fatal-by-construction: the value never
         * reaches JS, so no handler can ever attach, and the
         * unhandled-rejection tripwire kills the process under pool
         * overflow — the discard variant takes this same quiet road. */
        return -2; /* caller settles the exchange with the reason */
    }
    FetchBody* b = &sBodies[slot];
    memset(b, 0, sizeof *b);
    b->active = 1;
    b->fd = (int)fd;
    b->framing = framing;
    b->contentLen = contentLen;
    b->responseV = M_UNDEFINED;
    b->iterPending = M_UNDEFINED;
    b->textPending = M_UNDEFINED;
    b->raw = raw;
    b->rawLen = rawLen;
    /* the leftover allocation is exactly rawLen bytes (or 1 when
     * rawLen == 0); rawCap must not over-declare it — the streaming
     * memcpy grows from here, and headroom lives in the realloc
     * branch, not in the handoff */
    b->rawCap = rawLen ? rawLen : 1;
    b->acc = NULL;
    b->accLen = b->accCap = 0;
    b->iterDelivered = 0;

    /* the JS Response */
    MObject* res = m_object_new();
    res->proto = sResponseProto;
    m_object_set(res, value_key("status"), m_number_value((double)resp->status));
    m_object_set(res, value_key("statusText"),
                 m_ptr_value(m_string_new(resp->phrase, (uint32_t)strlen(resp->phrase))));
    m_object_set(res, value_key("ok"),
                 (resp->status >= 200 && resp->status < 300) ? M_TRUE : M_FALSE);
    MValue headersVal = headers_make_empty();
    for (size_t i = 0; i < resp->headers.len; i++)
        headers_set_lower(m_as_obj(headersVal), resp->headers.items[i].key,
                          strlen(resp->headers.items[i].key), resp->headers.items[i].value, NULL);
    m_object_set(res, value_key("headers"), headersVal);

    /* the body object: its own iterator, the slot keyed by hidden "b" */
    MObject* bodyo = m_object_new();
    m_object_set(bodyo, hidden_key("b"), m_number_value((double)slot));
    m_object_set(bodyo, hidden_key("res"), m_obj_value(res)); /* backref — the shared reader lock lives on res */
    /* the iterator faces: @@asyncIterator returns self (single
     * consumer — node's reader lock); next() answers promises.
     * Symbol.asyncIterator is the plain string in the Mikro profile
     * (vm.c's own law), so the property key is "asyncIterator" */
    {
        MFn* aiFn = m_native_fn_at(vm, m_registry_offset(MREG_BODY_METHODS, 0));
        MFn* nextFn = m_native_fn_at(vm, m_registry_offset(MREG_BODY_METHODS, 1));
        m_native_fn_set_name(aiFn, "asyncIterator");
        m_native_fn_set_name(nextFn, "next");
        m_object_set(bodyo, value_key("next"), m_fn_value(nextFn));
        /* the wellknown key: resolve Symbol.asyncIterator exactly the
         * way the for-await boot does (the fnprops chain — a real
         * symbol in this engine) and plant the self-iterator under
         * it; anything else and OP_AFOR_BOOT reports not-iterable */
        MValue aiKey = M_UNDEFINED;
        int gi = host_global_index("Symbol");
        MValue sv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
        if (m_is_fn(sv)) {
            FnProp* fp = fnprops_find(m_as_fn(sv));
            if (fp && fp->props)
                aiKey = m_object_get(fp->props,
                                      m_ptr_value(m_string_ascii("asyncIterator")));
        }
        if (aiKey != M_UNDEFINED)
            m_object_set(bodyo, aiKey, m_fn_value(aiFn));
        else {
            m_object_set(bodyo, value_key("asyncIterator"), m_fn_value(aiFn));
            m_object_set(bodyo,
                         m_ptr_value(m_string_new("Symbol(asyncIterator)", 21)),
                         m_fn_value(aiFn));
        }
    }
    m_object_set(res, value_key("body"), m_obj_value(bodyo));

    m_object_set(res, hidden_key("bi"), m_number_value((double)slot));
    b->responseV = m_obj_value(res);

    /* seed: parse whatever already carried past the head */
    if (framing == 0) body_parse_cl(vm, b);
    else if (framing == 1) body_parse_chunked(vm, b);
    else if (rawLen) {
        body_take(vm, b, b->raw, b->rawLen);
        b->rawLen = 0;
    }
    if (!b->done && b->fd >= 0) {
        /* register for arrivals once seeding survived — every framing:
         * a Content-Length body can arrive in pieces past the head.
         * (the head-window leftover usually carries the whole body on
         * loopback; a slow peer must not strand the response) */
        loop_add(b->fd, MIKRO_POLL_READ);
    }
    if (b->done && b->fd >= 0) { loop_del(b->fd); close(b->fd); b->fd = -1; }

    *outRes = m_obj_value(res);
    return 0;
}

/* the stable signatures: legacy full-read (redirect hops + any
 * internal consumer), and the head-only variant (the final hop) */
/* RFC 7230 §3.1.1 method token — node enforces this (and uppercases
 * the method); mikro refuses the invalid shape the same way */
static int method_ok(const char* s, size_t n) {
    if (n == 0 || n > 31) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                 (c >= '0' && c <= '9');
        if (!ok) ok = (c == '!' || c == '#' || c == '$' || c == '%' ||
                       c == '&' || c == '\'' || c == '*' || c == '+' ||
                       c == '-' || c == '.' || c == '^' || c == '_' ||
                       c == '`' || c == '|' || c == '~');
        if (!ok) return 0;
    }
    return 1;
}

/* RFC 7230 §3.3.4: TE is a comma-separated list of codings with OWS;
 * the exact token "chunked" decides framing. A substring match on
 * "chunked" misclassifies e.g. "notchunked" */
static int te_has_chunked(const char* te) {
    const char* p = te;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        const char* start = p;
        while (*p && *p != ',') p++;
        const char* end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
        if ((size_t)(end - start) == 7 && strncasecmp(start, "chunked", 7) == 0)
            return 1;
    }
    return 0;
}

static MValue native_fetch(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 1 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "fetch requires a string URL");
    MString* urlStr = (MString*)m_as_ptr(args[0]);
    MObject* init = (argc >= 2 && m_is_obj(args[1])) ? m_as_obj(args[1]) : NULL;

    /* spec fetch never throws synchronously (except arg-type); everything
     * else is a rejected promise — the bundles' catch() flows rely on it */
    UrlParts p;
    char* usrc = m_str_utf8dup(urlStr);
    int upr = m_url_parse_absolute(usrc, strlen(usrc), &p);
    free(usrc);
    if (upr != 0)
        return promise_rejected(vm, make_reason(vm, "TypeError", "fetch failed: invalid URL", NULL));
    char hostHeader[312];
    hostHeader[0] = '\0';
    if (strcmp(p.scheme, "http") != 0) {
        if (strcmp(p.scheme, "https") == 0) {
            char laneErr[1024];
            if (lane_apply(&p, hostHeader, laneErr) < 0)
                return promise_rejected(vm, make_reason(vm, "TypeError", laneErr, NULL));
        } else {
            char schemeMsg[176];
            snprintf(schemeMsg, sizeof schemeMsg,
                     "fetch failed: the '%.48s' scheme is not in the Mikro profile (http only)",
                     p.scheme);
            return promise_rejected(vm, make_reason(vm, "TypeError", schemeMsg, NULL));
        }
    }
    uint32_t port = p.port[0] ? (uint32_t)strtoul(p.port, NULL, 10) : 80;
    if (port == 0 || port > 65535)
        return promise_rejected(vm, make_reason(vm, "TypeError", "fetch failed: invalid port", NULL));
    if (p.hostname[0] != '\0' && strcmp(p.hostname, "localhost") != 0) {
        struct in_addr probe;
        if (inet_pton(AF_INET, p.hostname, &probe) != 1)
            return promise_rejected(vm,
                make_reason(vm, "TypeError",
                            "fetch failed: DNS names are not supported in mikro (numeric IPs and localhost only)",
                            NULL));
    }

    /* method (default GET) */
    char method[32] = "GET";
    if (init) {
        MValue m = m_object_get(init, value_key("method"));
        if (m != M_UNDEFINED && !m_is_string(m))
            m = m_ptr_value(m_value_string(m)); /* node coerces: String(init.method) */
        if (m_is_string(m)) {
            MString* ms = (MString*)m_as_ptr(m);
            int mh = 0;
            char mtmp[64];
            char* mv = wire_view(ms, mtmp, sizeof mtmp, &mh);
            size_t ml = strlen(mv);
            int okm = method_ok(mv, ml);
            if (okm) { /* node uppercases */
                for (size_t i = 0; i < ml; i++)
                    if (mv[i] >= 'a' && mv[i] <= 'z') mv[i] = (char)(mv[i] - 32);
                snprintf(method, sizeof method, "%s", mv);
            }
            if (mh) free(mv);
            if (!okm)
                return promise_rejected(vm,
                    make_reason(vm, "TypeError", "fetch failed: invalid method", NULL));
        }
    }

    /* headers (plain object or Headers) */
    CPairList reqHeaders;
    memset(&reqHeaders, 0, sizeof reqHeaders);
    MValue signal = M_UNDEFINED;
    if (init) {
        MValue h = m_object_get(init, value_key("headers"));
        if (m_is_obj(h)) {
            MObject* ho = m_as_obj(h);
            int prc = (ho->proto == sHeadersProto)
                ? pairs_from_headers(vm, &reqHeaders, ho)
                : pairs_from_plain_object(vm, &reqHeaders, ho);
            if (prc != 0)
                return promise_rejected(vm, make_reason(vm, "TypeError",
                    "fetch failed: invalid header name", NULL));
        }
        signal = m_object_get(init, value_key("signal"));
    }

    /* body */
    const uint8_t* bodyBytes = NULL;
    size_t bodyLen = 0;
    MString* bodyTmp = NULL;
    char* bodyFetchUtf8 = NULL; /* request-body bytes (heap, exchange-owned) */
    if (init) {
        MValue b = m_object_get(init, value_key("body"));
        if (m_is_string(b)) {
            uint32_t blen0 = 0; /* u32 is the wire converter's width;
                                   bodyLen (size_t) takes it after */
            bodyFetchUtf8 = m_string_utf8((MString*)m_as_ptr(b), &blen0);
            bodyLen = blen0;
            bodyBytes = (const uint8_t*)bodyFetchUtf8;
        } else if (m_is_buffer(b)) {
            /* byte-string payload: pack the units out to real bytes */
            MBuffer* bb = m_as_buffer(b);
            uint32_t bn = bb->data->len;
            uint8_t* packed = malloc(bn ? bn : 1);
            if (!packed) m_fatal("out of memory");
            for (uint32_t i = 0; i < bn; i++) packed[i] = (uint8_t)bb->data->units[i];
            bodyBytes = packed;
            bodyFetchUtf8 = (char*)packed;
            bodyLen = bn;
        } else if (m_is_typedarray(b) || m_is_dataview(b) ||
                   m_is_arraybuffer(b)) {
            /* the views/buffer are the byte world */
            uint32_t bn = 0;
            uint8_t* packed = m_bytes_of_ta(b, &bn);
            bodyBytes = packed;
            bodyFetchUtf8 = (char*)packed;
            bodyLen = bn;
        } else if (b != M_UNDEFINED && b != M_NULL) {
            bodyTmp = m_value_string(b);
            uint32_t blen1 = 0;
            bodyFetchUtf8 = m_string_utf8(bodyTmp, &blen1);
            bodyLen = blen1;
            bodyBytes = (const uint8_t*)bodyFetchUtf8;
        }
    }

    /* pre-aborted signal: reject before any byte is sent */
    if (signal != M_UNDEFINED && aborted_signal(signal)) {
        free((void*)bodyBytes); /* ownership never moved into an exchange */
        return promise_rejected(vm, make_reason(vm, "AbortError", "The operation was aborted.", NULL));
    }

    /* redirect policy */
    const char* redirectMode = "follow";
    if (init) {
        MValue r = m_object_get(init, value_key("redirect"));
        if (m_is_string(r)) {
            MString* rs = (MString*)m_as_ptr(r);
            if (m_string_eq_ascii(rs, "manual")) redirectMode = "manual";
        }
    }

    /* ── the async exchange: allocate a slot, arm the overall-deadline
     * watchdog, hand the fd to the loop, settle later (node's law).
     * When every slot is occupied the request PARKS in the bounded
     * FIFO queue (queue section above): the returned promise stays
     * pending until promotion, abort, or the overall deadline ── */
    MValue fetchPromise;
    FetchExchange* ex = exchange_take(vm, &fetchPromise);
    if (!ex) {
        int rmode = strcmp(redirectMode, "follow") == 0 ? 0 : 1;
        CPairList* ph = (CPairList*)malloc(sizeof *ph);
        if (ph) memcpy(ph, &reqHeaders, sizeof *ph);
        QueuePushResult qr = QUEUE_OOM;
        if (ph) {
            MValue queued;
            qr = queue_push(vm, method, hostHeader, &p, ph,
                            (uint8_t*)bodyBytes, bodyLen, signal, rmode, &queued);
            if (qr == QUEUE_OK) return queued; /* pending until promoted */
        }
        free(ph);
        free((void*)bodyBytes); /* ownership stayed with us */
        if (qr == QUEUE_OOM)
            return promise_rejected(vm, make_reason(vm, "TypeError",
                "fetch failed: network error", fetch_errno_code(ENOMEM)));
        return promise_rejected(vm, make_reason(vm, "TypeError",
            "fetch failed: too many concurrent fetches (profile bound)", NULL));
    }
    ex->redirectMode = strcmp(redirectMode, "follow") == 0 ? 0 : 1;
    snprintf(ex->method, sizeof ex->method, "%s", method);
    memcpy(ex->hostHeader, hostHeader, sizeof hostHeader);
    ex->cur = malloc(sizeof *ex->cur);
    memcpy(ex->cur, &p, sizeof p);
    ex->reqHeaders = malloc(sizeof *ex->reqHeaders);
    memcpy(ex->reqHeaders, &reqHeaders, sizeof reqHeaders);
    /* body ownership transfers into the exchange (freed on release) */
    ex->body = (uint8_t*)bodyBytes;
    ex->bodyLen = bodyLen;
    bodyBytes = NULL;
    bodyFetchUtf8 = NULL;
    ex->signalV = signal;
    ex->deadline = mono_ms() + FETCH_TIMEOUT_MS;
    ex->hop = 0;
    {
        intptr_t idx = (intptr_t)(ex - sExchanges);
        int wid = m_ctimer_add(FETCH_TIMEOUT_MS, exchange_watchdog, (void*)idx);
        if (wid >= 0) ex->watchdogId = wid;
        else {
            /* fail closed: a silent peer must never hang the process */
            exchange_settle_reject(ex,
                make_reason(vm, "TypeError", "fetch failed: network error", NULL));
            return fetchPromise;
        }
    }
    exchange_begin(ex);
    return fetchPromise;
}

static const MNativeEntry kFetchNatives[] = {
    {"fetch", native_fetch},
};
const MNativeEntry* m_fetch_natives(uint32_t* count) {
    *count = sizeof kFetchNatives / sizeof kFetchNatives[0];
    return kFetchNatives;
}

/* ───────────────────── init ───────────────────── */

void m_fetch_init(VM* vm) {
    if (fetch_inited) return;
    fetch_inited = 1;

    sSignalProto = m_object_new();
    sControllerProto = m_object_new();
    sHeadersProto = m_object_new();
    sResponseProto = m_object_new();

    uint32_t n;
    const MNativeEntry* ents = m_registry_table(MREG_RESPONSE_METHODS, &n);
    for (uint32_t k = 0; k < n; k++) {
        MFn* fn = m_native_fn_at(vm, m_registry_offset(MREG_RESPONSE_METHODS, k));
        m_native_fn_set_name(fn, ents[k].name);
        m_object_set(sResponseProto,
                     m_ptr_value(m_string_new(ents[k].name, (uint32_t)strlen(ents[k].name))),
                     m_fn_value(fn));
    }
    ents = m_registry_table(MREG_HEADERS_METHODS, &n);
    for (uint32_t k = 0; k < n; k++) {
        MFn* fn = m_native_fn_at(vm, m_registry_offset(MREG_HEADERS_METHODS, k));
        m_native_fn_set_name(fn, ents[k].name);
        m_object_set(sHeadersProto,
                     m_ptr_value(m_string_new(ents[k].name, (uint32_t)strlen(ents[k].name))),
                     m_fn_value(fn));
    }
    ents = m_registry_table(MREG_CONTROLLER_METHODS, &n);
    for (uint32_t k = 0; k < n; k++) {
        MFn* fn = m_native_fn_at(vm, m_registry_offset(MREG_CONTROLLER_METHODS, k));
        m_native_fn_set_name(fn, ents[k].name);
        m_object_set(sControllerProto,
                     m_ptr_value(m_string_new(ents[k].name, (uint32_t)strlen(ents[k].name))),
                     m_fn_value(fn));
    }

    /* fnprops for the two constructors (instanceof anchors). The boot
     * pass already planted each ctor's own .prototype prop from p->proto
     * at global-materialization time — but the protos only exist here,
     * so re-plant .prototype now against the real objects (otherwise the
     * export is missing and `x instanceof C` resolves false). */
    {
        MFn* fn = m_native_fn_at(vm, m_registry_offset(MREG_HEADERS_CTOR, 0));
        m_native_fn_set_name(fn, "Headers");
        FnProp* p = m_fnprops_attach(vm, fn);
        p->proto = sHeadersProto;
        if (!p->props) p->props = m_object_new();
        m_object_set(p->props, m_ptr_value(m_string_new("prototype", 9)),
                     m_obj_value(sHeadersProto));
        m_object_set_attrs(p->props, m_ptr_value(m_string_new("prototype", 9)), 0);
    }
    {
        MFn* fn = m_native_fn_at(vm, m_registry_offset(MREG_CONTROLLER_CTOR, 0));
        m_native_fn_set_name(fn, "AbortController");
        FnProp* p = m_fnprops_attach(vm, fn);
        p->proto = sControllerProto;
        if (!p->props) p->props = m_object_new();
        m_object_set(p->props, m_ptr_value(m_string_new("prototype", 9)),
                     m_obj_value(sControllerProto));
        m_object_set_attrs(p->props, m_ptr_value(m_string_new("prototype", 9)), 0);
    }
    {
        MFn* fn = m_native_fn_at(vm, m_registry_offset(MREG_SIGNAL_CTOR, 0));
        m_native_fn_set_name(fn, "AbortSignal");
        FnProp* p = m_fnprops_attach(vm, fn);
        p->proto = sSignalProto;
        if (!p->props) p->props = m_object_new();
        m_object_set(p->props, m_ptr_value(m_string_new("prototype", 9)),
                     m_obj_value(sSignalProto));
        m_object_set_attrs(p->props, m_ptr_value(m_string_new("prototype", 9)), 0);
    }
}
