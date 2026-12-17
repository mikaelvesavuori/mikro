#ifndef MIKRO_FETCH_H
#define MIKRO_FETCH_H

#include "object.h"
#include "value.h"
#include "vm.h"

/* The blocking HTTP/1.x client tier — fetch + Response + Headers +
 * AbortController, with synchronous settlement (fetch settles its
 * promise inline, exactly like fs/promises). Binding design notes:
 *
 * - Blocking I/O: fetch performs connect/send/recv inline and returns
 * an already-settled promise; `await fetch(...)` assimilates, so the
 * bundles read exactly as on Node. No event-loop interaction.
 * - Numeric IPv4 hosts only ("localhost" → 127.0.0.1); no DNS and no
 * TLS. http:// only — https:// is a TypeError at fetch time (edge
 * proxy policy, like node:https/http2).
 * - Boundaries (hard): connect 10 s, total 30 s, response ≤ 16 MiB,
 * headers ≤ 16 KiB. Requests carry Connection: close and are read
 * to end-of-stream (or to the announced Content-Length, whichever
 * comes first); Transfer-Encoding: chunked responses are decoded.
 * - Redirects: followed up to 5 hops; 303 (and 301/302 against POST)
 * rewrite the method to GET and drop the body, 307/308 preserve it;
 * init.redirect === "manual" returns the 3xx response as-is.
 * - Errors: network failures reject with TypeError("fetch failed")
 * carrying .code (ECONNREFUSED/ETIMEDOUT/…). AbortError before any
 * byte is sent (signal already aborted) rejects with name
 * "AbortError". abort() cannot interrupt a blocked fetch (the
 * single-threaded VM never pumps timers inside the call); the
 * internal deadlines are the backstop — documented deviation.
 * - Response methods are synchronous (text/json/arrayBuffer return
 * values; await assimilates). Spec returns promises. arrayBuffer()
 * returns a Buffer-backed value (mikro has no ArrayBuffer); it is
 * what Buffer.from() copies.
 * - Headers is a real global class: entries are not own-enumerable
 * (engine-private list); new Headers([init]) where init is a plain
 * object or another Headers; .set lowercases-once semantics
 * (case-insensitive find/overwrite), .get is case-insensitive.
 */

void m_fetch_init(VM* vm);
const MNativeEntry* m_response_methods_natives(uint32_t* count);
const MNativeEntry* m_body_methods_natives(uint32_t* count);
void m_fetch_body_ready(VM* vm, int fd, int revents); /* the demux tail */
void m_fetch_gc_boot(void);                            /* the roots hook */
const MNativeEntry* m_headers_methods_natives(uint32_t* count);
const MNativeEntry* m_headers_ctor_natives(uint32_t* count);
const MNativeEntry* m_controller_methods_natives(uint32_t* count);
const MNativeEntry* m_controller_ctor_natives(uint32_t* count);
const MNativeEntry* m_fetch_natives(uint32_t* count);

#endif
