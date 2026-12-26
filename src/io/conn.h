#ifndef MIKRO_CONN_H
#define MIKRO_CONN_H

#include "common.h"
#include "object.h"

/* The live connection — mikro's HTTP/1.x server, the live-io client
 * sockets and the WebSocket conns share this table.
 * Historically private to net.c; the WebSocket tier (src/ws.c) drives
 * post-upgrade connections through the same machinery. */

#define NET_MAX_LISTEN 64
/* the connection-table bound is runtime-configurable (MIKRO_MAX_CONN,
 * default 1024) and lives in net.c — there is no compile-time cap here */

typedef struct {
    int active;
    int stale;          /* torn down during this io batch */
    int fd;
    int http;           /* 1 = HTTP server mode; 0 = raw TCP (net) */
    MValue server;      /* the JS server object; rooted by the table */
    /* input accumulation (head + body share one growable buffer) */
    uint8_t* rbuf;
    size_t rlen, rcap;
    /* parsed head state (valid once \r\n\r\n seen) */
    int headParsed;
    size_t headLen;     /* bytes through the \r\n\r\n */
    size_t bodyLen;     /* content-length */
    char method[12];
    char target[2048];
    char version[12];
    char connClose;     /* request had Connection: close */
    char kaFlag;        /* request had Connection: keep-alive */
    int httpMinor;      /* 0 or 1 */
    MValue headerKvs;   /* hidden: parsed [name, value] pairs as an array */
    MValue socketV;     /* cached req.socket object — one per connection,
                         * rebuilt never (node truth), rooted by the table */
    char remote[64];    /* resolved peer address (accept-time, once) */
    /* output queue (bytes pending on the socket) */
    uint8_t* wbuf;
    size_t wlen, woff, wcap;
    int wantWrite;
    int closeAfterFlush;
    /* — the client socket tier (live bidirectional io) — */
    int client;          /* live-dispatch mode: net.createConnection */
    int connecting;       /* nonblocking connect pending (client) */
    int encoding;         /* 0 = Buffer payloads on 'data'; 1 = utf8 */
    int endQueued;        /* user end(): fin after drain */
    int shutdownSent;     /* our fin went out */
    int endEmitted;       /* peer fin seen, 'end' emitted once */
    int closeEmitted;     /* 'close' emitted once guard */
    int hadErr;           /* the close(hadError) law */
    int remotePort;       /* the dial target (client) */
    int allowHalfOpen;    /* node default false: peer fin auto-ends us */
    int readEnded;        /* peer fin consumed (half-open keeps writes) */
    uint8_t u8rem[4];     /* utf8 split-codepoint hold-back */
    int u8remLen;
    MValue writeCbs[8];   /* write(payload, cb): FIFO, fired on drain */
    int writeCbCount;
    /* — the live response (write-then-return) — */
    MValue liveRes;       /* the res object, rooted while live   */
    MValue resAnchor;     /* the res object across handler + jobs drain —
                           * the raw C local is not a GC root; without it a
                           * GC inside the drain freed reso while it was
                           * still in use (SIGSEGV under load) */
    int liveInbound;      /* discarded request bytes while live  */
    /* — the WebSocket upgrade (the http conn leaves the
     * request cycle for good; frames ride conn_queue verbatim) — */
    int upgraded;         /* 1 = a WS conn (frame I/O, not http)  */
    int wsSlot;           /* index+1 into the WS tier's slot table */
} MConn;

/* the WS tier's outputs — the id for the slot and raw io hooks */
struct VM;
void m_ws_write_raw(MConn* c, const uint8_t* bytes, size_t n); /* conn_queue */
void m_ws_flush(struct VM* vm, MConn* c);                      /* conn_flush */
void m_ws_teardown(struct VM* vm, MConn* c);                   /* conn_destroy */
uint32_t m_ws_slot_index(MConn* c);                            /* the table position */

#endif
