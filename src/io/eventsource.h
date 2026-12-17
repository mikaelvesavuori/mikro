#ifndef MIKRO_EVENTSOURCE_H
#define MIKRO_EVENTSOURCE_H

#include "common.h"
#include "value.h"
#include "host.h"

typedef struct VM VM;

/* registry: ctor segment (1 entry, like every isCtor global) + methods
 * segment (close/addEventListener/removeEventListener + the hidden
 * "\x01reconnect" tick — never attached to the prototype) */
const MNativeEntry* m_eventsource_ctor_natives(uint32_t* count);
const MNativeEntry* m_eventsource_methods_natives(uint32_t* count);

/* the substrate's fourth fd→consumer (server accept, live sockets,
 * fetch bodies, this) — routed by the net.c demux tail */
void m_eventsource_ready(VM* vm, int fd, int revents);
void m_eventsource_gc_boot(void);
/* handed the hidden tick fn by the vm boot (the reconnect timer rides
 * the JS timer wheel) */
void m_eventsource_set_tick_value(MValue tickFn);

#endif
