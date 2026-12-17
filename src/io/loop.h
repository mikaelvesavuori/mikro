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
