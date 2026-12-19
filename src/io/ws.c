/*
 * WebSocket. Server-side only, plaintext ws:// (wss is
 * out-of-profile to the edge, /0004). RFC 6455's core: the upgrade
 * handshake (in net.c — the HTTP machinery owns conn detection) and
 * the frame codec below.
 *
 * Frame law (node's ws package semantics, pinned vs the node WebSocket
 * global client):
 * - inbound: fin/opcode/mask/length with 16/64-bit extended lengths;
 * client frames unmasked → close 1002 + teardown; control frames
 * demand fin + ≤125 B; opcodes 0x3–0x7/0xB–0xF → close 1002;
 * continuation with no open fragment → close 1002; a new data
 * opcode mid-fragment → close 1002; message cap 1 MiB → close 1009.
 * - fragmentation reassembles; control frames may interleave.
 * - text payloads are UTF-8-validated strictly — invalid → close 1007.
 * - ping auto-pongs with the echoed payload (and emits 'ping');
 * pongs emit 'pong' only.
 * - close: on receipt, echo the close (echo the code if valid, else
 * 1000; reason ≤ 123 B, UTF-8) then teardown after flush; concurrent
 * close is safe; after close no data frames are sent. A peer that
 * vanishes without a close frame → 'close' with 1006.
 * - outbound frames are never masked (RFC), always fin.
 *
 * Caps: 16 concurrent WS connections (loud refusal at the upgrade);
 * 1 MiB per message; the head reuses the HTTP rbuf machinery.
 *
 * The connection object is the ws-package shape on mikro's EventEmitter
 * (proto chains to the events methods object): 'message' (string|Buffer,
 * isBinary), 'close' (code, reason), 'error', 'ping', 'pong', and the
 * methods send/close/ping/terminate. `this` inside handlers is the
 * connection. No global WebSocket — server API, emitter law.
 */
#include "ws.h"
#include "conn.h"
#include "loop.h"
#include "object.h"
#include "gc.h"
#include "vm.h"
#include "value.h"
#include "host.h"
#include "events.h"
#include "sha1.h"
#include <sys/socket.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define WS_MAX 16
#define WS_MESSAGE_MAX (1u * 1024u * 1024u)
#define WS_CLOSE_REASON_MAX 123
#define WS_PING_PAYLOAD_MAX 125

typedef struct {
    int active;
    int stale;
    MConn* conn;
    MValue root;            /* m_obj_value(ws object) — GC root */
    MObject* source;
    uint8_t readyState;     /* 1 open, 2 closing, 3 closed       */
    uint8_t closeSent;
    uint8_t fragOp;         /* 0 none, 1 text, 2 binary          */
    uint8_t* msgBuf; size_t msgLen, msgCap;
} WsConn;

static WsConn sWs[WS_MAX];
static MObject* sWsProto = NULL;

static MValue value_key(const char* s) {
    return m_ptr_value(m_string_new(s, (uint32_t)strlen(s)));
}
static MString* ascii(const char* s) { return m_string_new(s, (uint32_t)strlen(s)); }

uint32_t m_ws_active_count(void) {
    uint32_t n = 0;
    for (int i = 0; i < WS_MAX; i++) if (sWs[i].active) n++;
    return n;
}

static int ws_slot_index(const WsConn* w) {
    for (int i = 0; i < WS_MAX; i++) if (&sWs[i] == w) return i;
    return -1;
}
static WsConn* ws_slot_by_conn(MConn* c) {
    for (int i = 0; i < WS_MAX; i++)
        if (sWs[i].active && sWs[i].conn == c) return &sWs[i];
    return NULL;
}
static WsConn* ws_slot_alloc(void) {
    for (int i = 0; i < WS_MAX; i++)
        if (!sWs[i].active) { memset(&sWs[i], 0, sizeof sWs[i]); return &sWs[i]; }
    return NULL;
}
static void ws_slot_release(WsConn* w) {
    free(w->msgBuf); w->msgBuf = NULL; w->msgLen = w->msgCap = 0;
    w->fragOp = 0;
    if (w->conn) w->conn->upgraded = 0;
    w->conn = NULL;
    w->source = NULL;
    w->root = M_UNDEFINED;
    w->active = 0;
}

static void roots_ws(void) {
    for (int i = 0; i < WS_MAX; i++)
        if (sWs[i].active && sWs[i].root != M_UNDEFINED) gc_mark_v(sWs[i].root);
    /* the lazily-minted WebSocket prototype — GC slab singleton */
    if (sWsProto) gc_mark_any(sWsProto);
}
void m_ws_gc_boot(void) { gc_add_roots(roots_ws); }

/* ───────────── base64 (encode only — the accept needs it) ─────── */

static void b64_encode(const uint8_t* in, size_t n, char* out) {
    static const char kA[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        int have2 = (i + 1) < n, have3 = (i + 2) < n;
        if (have2) v |= (uint32_t)in[i + 1] << 8;
        if (have3) v |= (uint32_t)in[i + 2];
        out[o++] = kA[(v >> 18) & 0x3f];
        out[o++] = kA[(v >> 12) & 0x3f];
        out[o++] = have2 ? kA[(v >> 6) & 0x3f] : '=';
        out[o++] = have3 ? kA[v & 0x3f] : '=';
    }
    out[o] = '\0';
}

void m_ws_accept_value(const char* key, char out[29]) {
    char concat[320];
    snprintf(concat, sizeof concat, "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    uint8_t digest[20];
    m_sha1(concat, strlen(concat), digest);
    b64_encode(digest, 20, out);
}

/* strict RFC 4648 base64 (24 chars, "==" suffix), the 16-byte key law */
int m_ws_key_valid(const char* key) {
    size_t n = strlen(key);
    if (n != 24) return 0;
    if (key[22] != '=' || key[23] != '=') return 0;
    for (size_t i = 0; i < 22; i++) {
        char ch = key[i];
        int ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                 (ch >= '0' && ch <= '9') || ch == '+' || ch == '/';
        if (!ok) return 0;
    }
    return 1;
}

/* ───────────── UTF-8 strict validator (text frames) ────────────── */

static int utf8_valid(const uint8_t* p, size_t n) {
    size_t i = 0;
    while (i < n) {
        uint8_t b = p[i];
        uint32_t cp; int need;
        if (b < 0x80) { i++; continue; }
        else if (b >= 0xC2 && b <= 0xDF) { cp = b & 0x1F; need = 1; }
        else if (b >= 0xE0 && b <= 0xEF) { cp = b & 0x0F; need = 2; }
        else if (b >= 0xF0 && b <= 0xF4) { cp = b & 0x07; need = 3; }
        else return 0;
        if (i + (size_t)need >= n) return 0;
        for (int k = 0; k < need; k++) {
            uint8_t cb = p[i + 1 + (size_t)k];
            if ((cb & 0xC0) != 0x80) return 0;
            cp = (cp << 6) | (cb & 0x3F);
        }
        if (need == 2 && cp < 0x800) return 0;      /* 3-byte overlong */
        if (need == 3 && cp < 0x10000) return 0;    /* 4-byte overlong */
        if (cp >= 0xD800 && cp <= 0xDFFF) return 0; /* surrogates */
        if (cp > 0x10FFFF) return 0;
        i += 1 + (size_t)need;
    }
    return 1;
}

/* ───────────── the emit helpers ─────────────────────────────────── */

static int ws_is_source(VM* vm, MValue thisv) {
    if (!m_is_obj(thisv)) return 0;
    MValue v = m_object_get(m_as_obj(thisv), m_ptr_value(ascii("\x01WS")));
    return v != M_UNDEFINED && m_to_number_value(vm, v) > 0;
}
static WsConn* ws_by_source(VM* vm, MValue thisv) {
    if (!m_is_obj(thisv)) return NULL;
    MValue v = m_object_get(m_as_obj(thisv), m_ptr_value(ascii("\x01WS")));
    if (v == M_UNDEFINED) return NULL;
    int idx = (int)m_to_number_value(vm, v) - 1;
    if (idx < 0 || idx >= WS_MAX || !sWs[idx].active) return NULL;
    return &sWs[idx];
}

static void ws_emit(VM* vm, WsConn* w, const char* event, MValue* args, uint32_t argc) {
    if (!w->active) return;
    m_ee_emit_n(vm, w->root, event, args, argc);
}

static void ws_set_rs(WsConn* w, uint8_t rs) {
    w->readyState = rs;
    m_object_set(m_as_obj(w->root), value_key("readyState"), m_number_value((double)rs));
}

/* ───────────── outbound frames (server: never masked) ─────────── */

static int ws_send_frame(VM* vm, WsConn* w, uint8_t opcode,
                         const uint8_t* payload, size_t n) {
    uint8_t hdr[10];
    size_t hn = 0;
    hdr[hn++] = (uint8_t)(0x80 | opcode);
    if (n < 126) hdr[hn++] = (uint8_t)n;
    else if (n <= 0xffff) {
        hdr[hn++] = 126;
        hdr[hn++] = (uint8_t)((n >> 8) & 0xff);
        hdr[hn++] = (uint8_t)(n & 0xff);
    } else {
        hdr[hn++] = 127;
        for (int i = 7; i >= 0; i--) hdr[hn++] = (uint8_t)((n >> (8 * i)) & 0xff);
    }
    m_ws_write_raw(w->conn, hdr, hn);
    if (n) m_ws_write_raw(w->conn, payload, n);
    m_ws_flush(vm, w->conn);
    return 0;
}

/* close codes legal on the wire (1000-1014 except reserved, and the
 * 3000-4999 private-use band) */
static int close_code_valid(uint16_t code) {
    if (code >= 1000 && code <= 1014) {
        return code != 1004 && code != 1005 && code != 1006;
    }
    return code >= 3000 && code <= 4999;
}

/* send a close frame; the connection will tear down after flush */
static void ws_send_close(VM* vm, WsConn* w, uint16_t code, const uint8_t* reason, size_t rlen) {
    uint8_t payload[2 + WS_CLOSE_REASON_MAX];
    size_t n = 0;
    payload[n++] = (uint8_t)(code >> 8);
    payload[n++] = (uint8_t)(code & 0xff);
    if (reason && rlen) { memcpy(payload + 2, reason, rlen); n += rlen; }
    ws_send_frame(vm, w, 0x8, payload, n);
    w->closeSent = 1;
    ws_set_rs(w, 2);
}

static void ws_fail(VM* vm, WsConn* w, uint16_t code) {
    if (!w->active) return;
    if (!w->closeSent) ws_send_close(vm, w, code, NULL, 0);
    ws_set_rs(w, 3);
    /* the peer will see the close frame; we do not wait for the reply
     * on a failed connection — teardown after flush */
    if (w->conn) m_ws_teardown(vm, w->conn);
}

/* ───────────── the connection object ────────────────────────────── */

MValue m_ws_conn_create(VM* vm, MConn* c) {
    (void)vm;
    WsConn* w = ws_slot_alloc();
    if (!w) return M_UNDEFINED;   /* caller refuses loudly */
    MObject* inst = m_object_new();
    inst->proto = sWsProto;
    w->active = 1;
    w->conn = c;
    w->source = inst;
    w->root = m_obj_value(inst);
    w->readyState = 1;
    w->closeSent = 0;
    w->fragOp = 0;
    w->msgLen = w->msgCap = 0;
    m_object_set(inst, value_key("readyState"), m_number_value(1));
    m_object_set(inst, value_key("protocol"), m_ptr_value(ascii("")));
    m_object_set(inst, value_key("extensions"), m_ptr_value(ascii("")));
    int idx = ws_slot_index(w);
    m_object_set(inst, m_ptr_value(ascii("\x01WS")), m_number_value((double)idx + 1));
    c->upgraded = 1;
    c->wsSlot = idx + 1;
    return w->root;
}

void m_ws_conn_release(struct VM* vm, MConn* c) {
    (void)vm;
    WsConn* w = ws_slot_by_conn(c);
    if (!w) return;
    /* nothing emits here — teardown happens via the io boundary or
     * an explicit close event from whoever initiates */
    ws_slot_release(w);
}

/* ───────────── the inbound parser ────────────────────────────────── */

static int ws_acc_ensure(WsConn* w, size_t extra) {
    if (w->msgLen + extra > WS_MESSAGE_MAX) return -1;
    if (w->msgCap >= w->msgLen + extra) return 0;
    size_t cap = w->msgCap ? w->msgCap * 2 : 256;
    while (cap < w->msgLen + extra) cap *= 2;
    uint8_t* nb = realloc(w->msgBuf, cap);
    if (!nb) return -1;
    w->msgBuf = nb; w->msgCap = cap;
    return 0;
}

static void ws_dispatch_message(VM* vm, WsConn* w) {
    uint8_t opcode = w->fragOp;
    w->fragOp = 0;
    if (opcode == 1) {
        if (!utf8_valid(w->msgBuf, w->msgLen)) { ws_fail(vm, w, 1007); return; }
        MValue str = m_ptr_value(m_string_new((const char*)w->msgBuf, (uint32_t)w->msgLen));
        MValue args[2] = { str, M_FALSE };
        ws_emit(vm, w, "message", args, 2);
    } else {
        MString* units = m_string_latin1((const char*)w->msgBuf, (uint32_t)w->msgLen);
        MValue buf = m_buffer_value(m_buffer_new(units));
        MValue args[2] = { buf, M_TRUE };
        ws_emit(vm, w, "message", args, 2);
    }
    w->msgLen = 0;
}

static void ws_handle_close(VM* vm, WsConn* w, const uint8_t* p, size_t n) {
    uint16_t code = 1000;
    const uint8_t* reason = NULL;
    size_t reasonLen = 0;
    if (n == 1) { ws_fail(vm, w, 1002); return; }        /* 1-byte payload illegal */
    if (n >= 2) {
        code = (uint16_t)((p[0] << 8) | p[1]);
        reason = p + 2;
        reasonLen = n - 2;
        if (!close_code_valid(code)) { ws_fail(vm, w, 1002); return; }
        if (reasonLen > WS_CLOSE_REASON_MAX || !utf8_valid(reason, reasonLen)) {
            ws_fail(vm, w, 1007);
            return;
        }
    }
    /* echo the close, symmetric to the peer's payload */
    if (!w->closeSent) ws_send_close(vm, w, code, reason, reasonLen);
    ws_set_rs(w, 3);
    MValue codeV = m_number_value((double)code);
    MValue reasonV = m_ptr_value(m_string_new(reason ? (const char*)reason : "",
                                              (uint32_t)reasonLen));
    MValue args[2] = { codeV, reasonV };
    ws_emit(vm, w, "close", args, 2);
    if (w->conn) m_ws_teardown(vm, w->conn);
}

void m_ws_inbound(VM* vm, MConn* c) {
    WsConn* w = ws_slot_by_conn(c);
    if (!w) return;
    uint8_t* rbuf = c->rbuf;
    for (;;) {
        if (c->rlen < 2) return;
        uint8_t b0 = rbuf[0], b1 = rbuf[1];
        uint8_t fin = b0 & 0x80, op = b0 & 0x0f;
        uint8_t masked = b1 & 0x80;
        uint32_t len;
        size_t off = 2;
        uint8_t len7 = b1 & 0x7f;
        if (len7 == 126) {
            if (c->rlen < 4) return;
            len = ((uint32_t)rbuf[2] << 8) | rbuf[3];
            off = 4;
        } else if (len7 == 127) {
            if (c->rlen < 10) return;
            uint64_t v = 0;
            for (int i = 0; i < 8; i++) v = (v << 8) | rbuf[2 + (size_t)i];
            if (v > WS_MESSAGE_MAX) { ws_fail(vm, w, 1009); return; }
            len = (uint32_t)v;
            off = 10;
        } else {
            len = len7;
        }
        if (len > WS_MESSAGE_MAX) { ws_fail(vm, w, 1009); return; }
        if (!masked) { ws_fail(vm, w, 1002); return; } /* client must mask */
        if (c->rlen < off + 4 + len) return;          /* wait for more */
        const uint8_t* mask = rbuf + off;
        const uint8_t* payload = rbuf + off + 4;
        uint8_t* tmp = NULL;
        const uint8_t* data = payload;
        if (len > 0) {
            tmp = malloc(len);
            if (!tmp) { ws_fail(vm, w, 1011); return; }
            for (uint32_t i = 0; i < len; i++) tmp[i] = (uint8_t)(payload[i] ^ mask[i % 4]);
            data = tmp;
        }
        /* consume the frame from rbuf */
        size_t consumed = off + 4 + len;
        memmove(rbuf, rbuf + consumed, c->rlen - consumed);
        c->rlen -= consumed;
        /* control frames: fin + ≤125 B */
        if (op >= 0x8) {
            if (!fin || len > 125) { free(tmp); ws_fail(vm, w, 1002); return; }
        }
        switch (op) {
            case 0x0: /* continuation */
                if (w->fragOp == 0) { free(tmp); ws_fail(vm, w, 1002); return; }
                if (ws_acc_ensure(w, len) != 0) { free(tmp); ws_fail(vm, w, 1009); return; }
                if (len) { memcpy(w->msgBuf + w->msgLen, data, len); w->msgLen += len; }
                free(tmp);
                if (fin) ws_dispatch_message(vm, w);
                break;
            case 0x1: /* text */
            case 0x2: /* binary */
                if (w->fragOp != 0) { free(tmp); ws_fail(vm, w, 1002); return; }
                w->fragOp = op;
                if (ws_acc_ensure(w, len) != 0) { free(tmp); ws_fail(vm, w, 1009); return; }
                if (len) { memcpy(w->msgBuf + w->msgLen, data, len); w->msgLen += len; }
                free(tmp);
                if (fin) ws_dispatch_message(vm, w);
                break;
            case 0x8: /* close */
                ws_handle_close(vm, w, data, len);
                free(tmp);
                return;               /* conn torn down or closing */
            case 0x9: /* ping */
                ws_send_frame(vm, w, 0xA, data, len);   /* auto-pong */
                {
                    MValue args[1] = { m_buffer_value(m_buffer_new(
                        m_string_latin1((const char*)data, (uint32_t)len))) };
                    ws_emit(vm, w, "ping", args, 1);
                }
                free(tmp);
                break;
            case 0xA: /* pong */
                {
                    MValue args[1] = { m_buffer_value(m_buffer_new(
                        m_string_latin1((const char*)data, (uint32_t)len))) };
                    ws_emit(vm, w, "pong", args, 1);
                }
                free(tmp);
                break;
            default:
                free(tmp);
                ws_fail(vm, w, 1002);
                return;
        }
        if (!c->active || c->stale) return;
    }
}

void m_ws_peer_eof(VM* vm, MConn* c) {
    WsConn* w = ws_slot_by_conn(c);
    if (!w) { /* upgraded slot lost — treat as plain teardown */ return; }
    ws_set_rs(w, 3);
    MValue code = m_number_value(1006);
    MValue reason = m_ptr_value(ascii(""));
    MValue args[2] = { code, reason };
    ws_emit(vm, w, "close", args, 2);
    if (w->conn) m_ws_teardown(vm, w->conn);
}

/* ───────────── the natives ──────────────────────────────────────── */

static int ws_payload_from_arg(VM* vm, MValue v, const uint8_t** out, size_t* outLen,
                               int* isText, int* owned) {
    (void)vm;
    if (m_is_string(v)) {
        /* utf8-encode the units into a fresh malloc'd buffer */
        uint32_t n = 0;
        MString* s = m_as_string(v);
        for (uint32_t i = 0; i < s->len; i++) {
            uint32_t u = s->units[i];
            if (u < 0x80) n += 1;
            else if (u < 0x800) n += 2;
            else if (u >= 0xD800 && u <= 0xDBFF && i + 1 < s->len &&
                     s->units[i + 1] >= 0xDC00 && s->units[i + 1] <= 0xDFFF) { n += 4; i++; }
            else n += 3;
        }
        uint8_t* buf = malloc(n + 1);
        if (!buf) return -1;
        uint32_t o = 0;
        for (uint32_t i = 0; i < s->len; i++) {
            uint32_t u = s->units[i];
            if (u < 0x80) buf[o++] = (uint8_t)u;
            else if (u < 0x800) { buf[o++] = (uint8_t)(0xC0 | (u >> 6)); buf[o++] = (uint8_t)(0x80 | (u & 0x3F)); }
            else if (u >= 0xD800 && u <= 0xDBFF && i + 1 < s->len &&
                     s->units[i + 1] >= 0xDC00 && s->units[i + 1] <= 0xDFFF) {
                uint32_t cp = 0x10000 + (((u - 0xD800) << 10) | (s->units[i + 1] - 0xDC00));
                buf[o++] = (uint8_t)(0xF0 | (cp >> 18));
                buf[o++] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
                buf[o++] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
                buf[o++] = (uint8_t)(0x80 | (cp & 0x3F));
                i++;
            } else {
                buf[o++] = (uint8_t)(0xE0 | (u >> 12));
                buf[o++] = (uint8_t)(0x80 | ((u >> 6) & 0x3F));
                buf[o++] = (uint8_t)(0x80 | (u & 0x3F));
            }
        }
        *out = buf; *outLen = o; *isText = 1; *owned = 1;
        return 0;
    }
    if (m_is_buffer(v)) {
        /* mikro's Buffer is the Latin1 world: one unit per byte, not a
         * contiguous byte array — re-encode like net.c's chunk path */
        MBuffer* b = m_as_buffer(v);
        size_t n = b->data->len;
        uint8_t* tmp = malloc(n ? n : 1);
        if (!tmp) return -1;
        for (size_t i = 0; i < n; i++) tmp[i] = (uint8_t)b->data->units[i];
        *out = tmp;
        *outLen = n;
        *isText = 0;
        *owned = 1;
        return 0;
    }
    if (m_is_typedarray(v) || m_is_dataview(v) || m_is_arraybuffer(v)) {
        /* the views/buffer are the byte world now */
        uint32_t n32 = 0;
        uint8_t* tmp = m_bytes_of_ta(v, &n32);
        *out = tmp;
        *outLen = n32;
        *isText = 0;
        *owned = 1;
        return 0;
    }
    return -1;
}

/* force-binary / force-text override: send(string, {binary:true}) or
 * send(buffer, {binary:false}) — node's ws option shape */
static int ws_binary_override(VM* vm, MValue opts, int current) {
    if (!m_is_obj(opts)) return current;
    MValue b = m_object_get(m_as_obj(opts), value_key("binary"));
    if (b == M_UNDEFINED) return current;
    return m_to_number_value(vm, b) != 0;
}

static MValue native_ws_send(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!ws_is_source(vm, thisv))
        m_throw_named(vm, "TypeError", "WebSocket.prototype.send called on a non-WebSocket receiver");
    WsConn* w = ws_by_source(vm, thisv);
    if (!w || w->readyState != 1) return M_TRUE;   /* closing/closed: silently drop (undici's law, probed against node) */
    if (argc < 1) m_throw_named(vm, "TypeError", "WebSocket.send requires (data, options?)");
    const uint8_t* payload; size_t payloadLen; int isText, owned = 0;
    if (ws_payload_from_arg(vm, args[0], &payload, &payloadLen, &isText, &owned) != 0)
        m_throw_named(vm, "TypeError", "WebSocket.send: data must be a string, a Buffer or a TypedArray");
    int binary = ws_binary_override(vm, argc >= 2 ? args[1] : M_UNDEFINED, !isText);
    int rc = ws_send_frame(vm, w, (uint8_t)(binary ? 0x2 : 0x1), payload, payloadLen);
    if (owned) free((void*)payload);
    (void)rc;
    return M_TRUE;
}

static MValue native_ws_close(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!ws_is_source(vm, thisv))
        m_throw_named(vm, "TypeError", "WebSocket.prototype.close called on a non-WebSocket receiver");
    WsConn* w = ws_by_source(vm, thisv);
    if (!w || w->readyState != 1) return M_UNDEFINED;
    uint16_t code = 1000;
    const uint8_t* reason = NULL; size_t reasonLen = 0;
    uint8_t reasonBuf[WS_CLOSE_REASON_MAX];
    if (argc >= 1 && m_is_number(args[0])) {
        double cd = m_to_number_value(vm, args[0]);
        if (cd != (double)(uint16_t)cd || !close_code_valid((uint16_t)cd))
            m_throw_named(vm, "RangeError", "WebSocket.close: invalid status code");
        code = (uint16_t)cd;
    }
    if (argc >= 2 && m_is_string(args[1])) {
        MString* s = m_as_string(args[1]);
        uint32_t o = 0;
        for (uint32_t i = 0; i < s->len && o < sizeof reasonBuf; i++) {
            uint32_t u = s->units[i];
            if (u < 0x80) reasonBuf[o++] = (uint8_t)u;
            else if (u < 0x800) { reasonBuf[o++] = (uint8_t)(0xC0 | (u >> 6)); reasonBuf[o++] = (uint8_t)(0x80 | (u & 0x3F)); }
            else if (u >= 0xD800 && u <= 0xDBFF && i + 1 < s->len &&
                     s->units[i + 1] >= 0xDC00 && s->units[i + 1] <= 0xDFFF) {
                uint32_t cp = 0x10000 + (((u - 0xD800) << 10) | (s->units[i + 1] - 0xDC00));
                reasonBuf[o++] = (uint8_t)(0xF0 | (cp >> 18));
                reasonBuf[o++] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
                reasonBuf[o++] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
                reasonBuf[o++] = (uint8_t)(0x80 | (cp & 0x3F));
                i++;
            } else { reasonBuf[o++] = (uint8_t)(0xE0 | (u >> 12)); reasonBuf[o++] = (uint8_t)(0x80 | ((u >> 6) & 0x3F)); reasonBuf[o++] = (uint8_t)(0x80 | (u & 0x3F)); }
        }
        if (o >= sizeof reasonBuf)
            m_throw_named(vm, "RangeError", "WebSocket.close: reason too long (max 123 bytes)");
        reason = reasonBuf;
        reasonLen = o;
    }
    ws_send_close(vm, w, code, reason, reasonLen);
    return M_UNDEFINED;
}

static MValue native_ws_ping(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!ws_is_source(vm, thisv))
        m_throw_named(vm, "TypeError", "WebSocket.prototype.ping called on a non-WebSocket receiver");
    WsConn* w = ws_by_source(vm, thisv);
    if (!w || w->readyState != 1) return M_UNDEFINED;
    const uint8_t* payload = NULL; size_t payloadLen = 0; int isText = 0, owned = 0;
    if (argc >= 1 && args[0] != M_UNDEFINED) {
        if (ws_payload_from_arg(vm, args[0], &payload, &payloadLen, &isText, &owned) != 0)
            m_throw_named(vm, "TypeError", "WebSocket.ping: payload must be a string or a Buffer");
        if (payloadLen > WS_PING_PAYLOAD_MAX) {
            if (owned) free((void*)payload);
            m_throw_named(vm, "RangeError", "WebSocket.ping: payload too big (max 125 bytes)");
        }
    }
    ws_send_frame(vm, w, 0x9, payload, payloadLen);
    if (owned) free((void*)payload);
    return M_UNDEFINED;
}

static MValue native_ws_terminate(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    if (!ws_is_source(vm, thisv))
        m_throw_named(vm, "TypeError", "WebSocket.prototype.terminate called on a non-WebSocket receiver");
    WsConn* w = ws_by_source(vm, thisv);
    if (!w || w->readyState == 3) return M_UNDEFINED;   /* idempotent close */
    ws_set_rs(w, 3);
    MValue code = m_number_value(1006);
    MValue reason = m_ptr_value(ascii(""));
    MValue closeArgs[2] = { code, reason };
    ws_emit(vm, w, "close", closeArgs, 2);
    if (w->conn) m_ws_teardown(vm, w->conn);
    return M_UNDEFINED;
}

static const MNativeEntry kWsMethodsNatives[] = {
    {"send", native_ws_send},
    {"close", native_ws_close},
    {"ping", native_ws_ping},
    {"terminate", native_ws_terminate},
};

const MNativeEntry* m_ws_methods_natives(uint32_t* count) {
    *count = sizeof kWsMethodsNatives / sizeof kWsMethodsNatives[0];
    return kWsMethodsNatives;
}

void m_ws_init(VM* vm) {
    static int done = 0;
    if (done) return;
    done = 1;
    MObject* ee = m_ee_methods_proto();
    sWsProto = m_object_new();
    sWsProto->proto = ee;             /* emitter rides the chain (node's ws law) */
    uint32_t n;
    const MNativeEntry* ents = m_registry_table(MREG_WS_METHODS, &n);
    for (uint32_t k = 0; k < n; k++) {
        MFn* fn = m_native_fn_at(vm, m_registry_offset(MREG_WS_METHODS, k));
        m_native_fn_set_name(fn, ents[k].name);
        m_object_set(sWsProto, m_ptr_value(m_string_new(ents[k].name,
                               (uint32_t)strlen(ents[k].name))),
                     m_fn_value(fn));
    }
    /* the browser-grade constants on the connection proto, node's law */
    static const char* kNames[] = { "CONNECTING", "OPEN", "CLOSING", "CLOSED" };
    static const double kNums[] = { 0, 1, 2, 3 };
    for (int k = 0; k < 4; k++)
        m_object_set(sWsProto, m_ptr_value(m_string_new(kNames[k],
                               (uint32_t)strlen(kNames[k]))),
                     m_number_value(kNums[k]));
}
