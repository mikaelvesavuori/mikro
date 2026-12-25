#ifndef MIKRO_FETCH_H
#define MIKRO_FETCH_H

#include "object.h"
#include "value.h"
#include "vm.h"

/* The HTTP/1.x client tier — fetch + Response + Headers +
 * AbortController. Loop-integrated: fetch returns a PENDING promise
 * and settles when the response head is complete (node's law), with
 * the body streaming on the fd demux. Genuinely concurrent fetches
 * interleave on the single thread. Binding design notes:
 *
 * - Async I/O: connect/send/head-read run as a loop-driven state
 * machine (C-timer watchdog bounds silent peers); in-flight exchanges
 * (up to 16) keep the process alive. Overflow PARKS in a bounded
 * 64-entry FIFO queue: parked requests keep the process alive too,
 * promote FIFO as slots free, and die either at the 30 s overall
 * deadline (counted from the call, not promotion) or on abort
 * (AbortError). Beyond 64 parked requests fetch rejects with
 * TypeError("fetch failed: too many concurrent fetches (profile
 * bound)"). `await fetch(...)` assimilates
 * in both engines, so the bundles read exactly as on Node.
 * - Numeric IPv4 hosts only ("localhost" → 127.0.0.1); no DNS and no
 * TLS. http:// only — https:// rides MIKRO_HTTPS_MAP (loopback
 * forwarder lane; see httpsmap.c) or is rejected (edge proxy policy).
 * - Boundaries (hard): connect 10 s, total 30 s (counted from the
 * call, parking included), response ≤ 16 MiB, headers ≤ 16 KiB,
 * 16 in-flight exchanges + 64 parked, 32 concurrent streaming bodies
 * (a completed body's bytes move to a GC-managed stash on the
 * Response — unconsumed bodies pin no slot). Requests carry
 * Connection: close and are read
 * to end-of-stream (or to the announced Content-Length, whichever
 * comes first); Transfer-Encoding: chunked responses are decoded.
 * - Redirects: followed up to 5 hops; 303 (and 301/302 against POST)
 * rewrite the method to GET and drop the body, 307/308 preserve it;
 * init.redirect === "manual" returns the 3xx response as-is.
 * - Errors: network failures reject with TypeError("fetch failed")
 * carrying .code (ECONNREFUSED/ETIMEDOUT/…). AbortError rejects with
 * name "AbortError" — both before any byte is sent and mid-flight
 * (the state machine checks the signal at every phase boundary).
 * The 30 s overall watchdog is the backstop.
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
void m_fetch_exchange_ready(VM* vm, int fd, int revents); /* the exchange demux */
void m_fetch_gc_boot(void);                            /* the roots hook */
const MNativeEntry* m_headers_methods_natives(uint32_t* count);
const MNativeEntry* m_headers_ctor_natives(uint32_t* count);
const MNativeEntry* m_controller_methods_natives(uint32_t* count);
const MNativeEntry* m_controller_ctor_natives(uint32_t* count);
const MNativeEntry* m_signal_ctor_natives(uint32_t* count);
const MNativeEntry* m_signal_statics_natives(uint32_t* count);
const MNativeEntry* m_signal_internal_natives(uint32_t* count);
const MNativeEntry* m_fetch_natives(uint32_t* count);

#endif
