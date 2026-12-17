#ifndef MIKRO_WS_H
#define MIKRO_WS_H

#include "common.h"
#include "value.h"
#include "host.h"
#include "conn.h"

typedef struct VM VM;

/* The WebSocket tier — , server-side only, plaintext ws://.
 * The http conn detecting a valid WS handshake hands off to this tier;
 * frames ride conn_queue/conn_flush verbatim. */

const MNativeEntry* m_ws_methods_natives(uint32_t* count);
void m_ws_init(VM* vm);          /* proto construction (called at net init) */
void m_ws_gc_boot(void);
uint32_t m_ws_active_count(void);
/* the handshake helpers the http machinery calls */
int m_ws_key_valid(const char* key);
void m_ws_accept_value(const char* key, char out[29]);/* for the loud WS_MAX refusal          */

/* create the connection object + slot, mark the conn upgraded */
MValue m_ws_conn_create(VM* vm, MConn* c);
/* release the slot tied to a conn being torn down (conn_destroy) */
void m_ws_conn_release(struct VM* vm, MConn* c);

/* inbound frame parser — fed c->rbuf bytes (conn machinery owns the
 * buffer; this consumes parsed frames out of it) */
void m_ws_inbound(VM* vm, MConn* c);
/* peer EOF without a close frame → 'close' with 1006 */
void m_ws_peer_eof(VM* vm, MConn* c);

#endif
