#ifndef MIKRO_NET_H
#define MIKRO_NET_H

#include "common.h"
#include "object.h"
#include "loop.h"

typedef struct VM VM;

const MNativeEntry* m_server_methods_natives(uint32_t* count); /* listen/close/address */
const MNativeEntry* m_res_methods_natives(uint32_t* count);    /* setHeader/writeHead/write/end */
const MNativeEntry* m_req_methods_natives(uint32_t* count);     /* on (eager body delivery) */
const MNativeEntry* m_net_module_natives(uint32_t* count);     /* createServer, Server, Socket, createConnection */
const MNativeEntry* m_sock_methods_natives(uint32_t* count);   /* connect/write/end/destroy/setEncoding */
const MNativeEntry* m_http_module_natives(uint32_t* count);    /* createServer, Server, IncomingMessage, ServerResponse */
const MNativeEntry* m_https_module_natives(uint32_t* count);   /* stubs */
const MNativeEntry* m_http2_module_natives(uint32_t* count);   /* stubs */
const MNativeEntry* m_tls_module_natives(uint32_t* count);      /* stubs */
const MNativeEntry* m_child_process_module_natives(uint32_t* count); /* stubs */

/* builds the shared protos (server/request/response + wires the ctor
 * fnprops for instanceof), idempotent; called from modules.c init */
void m_net_init(VM* vm);

/* read-once validation of MIKRO_MAX_REQUEST_BYTES and MIKRO_MAX_CONN;
 * call at process boot. Invalid values print a loud refusal to stderr
 * and exit(2). */
void m_net_check_config(void);

/* the loop's I/O demultiplex entry (registered in host/init wiring) */
void m_net_io_ready(VM* vm, const MLoopEvent* evs, int count);

#endif
