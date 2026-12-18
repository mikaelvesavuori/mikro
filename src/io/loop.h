#ifndef MIKRO_LOOP_H
#define MIKRO_LOOP_H

#include "common.h"

/*
 * Event loop — kqueue (darwin, dev) / epoll (Linux, production).
 * Single-threaded, run-to-completion: the loop pumps wall-clock
 * timers and socket readiness; every JS callback fires on this stack.
 *
 * Registration model: consumers (net/http) add fds with MIKRO_POLL_READ
 * / MIKRO_POLL_WRITE interest and a process-wide I/O handler receives the
 * demultiplexed events. Timer liveness (see timer.c) and registered fds both
 * keep the loop alive; when neither remains the process exits (that is what
 * ends OP_HALT).
 */

typedef struct VM VM;

#define MIKRO_POLL_READ  1
#define MIKRO_POLL_WRITE 2

typedef struct { int fd; int revents; } MLoopEvent;
typedef void (*MIoHandler)(VM* vm, const MLoopEvent* evs, int count);

/* C-callback timers (non-JS): one-shot deadlines for native async work
 * (fetch exchanges). Kept out of the JS timer table — no JS faces, no
 * ids leaked to the profile; the loop counts them as live (an in-flight
 * exchange keeps the process alive, like an open fd). */
typedef void (*MLoopCTimerFn)(VM* vm, void* ud);
int  m_ctimer_add(int64_t in_ms, MLoopCTimerFn fn, void* ud); /* id >= 0, -1 on failure */
void m_ctimer_cancel(int id);
int  m_ctimer_live_count(void);
void m_ctimer_fire_due(VM* vm);

int  loop_init(void);
void loop_close(void);
int  loop_add(int fd, unsigned events);   /* -1 on failure (bad fd/limit) */
int  loop_mod(int fd, unsigned events);
int  loop_del(int fd);
uint32_t loop_io_count(void);
int  loop_poll(int timeout_ms, MLoopEvent* out, int maxOut);
void m_loop_set_io_handler(MIoHandler fn);
void m_loop_run(VM* vm);                  /* OP_HALT's engine */

#endif
