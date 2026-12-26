#include "loop.h"
#include "timer.h"
#include "object.h"
#include "vm.h"
#include "gc.h"
#include <unistd.h>
#include <string.h>
#include <time.h>

#if defined(__linux__)
#define _GNU_SOURCE
#include <sys/epoll.h>
#elif defined(__APPLE__)
#include <sys/event.h>
#include <sys/time.h>
#include <stdlib.h>
#include <stdio.h>
#endif

#include <stdlib.h>

#define LOOP_FD_INIT 1024  /* starting capacity; the table grows on demand */
#define LOOP_FD_LIMIT (1 << 20) /* sanity bound for a nonsense fd */

static int64_t m_ctimer_next_due_ms(void);

static int      sLoopFd  = -1;
static uint32_t sIoCount = 0;
/* per-fd event records, indexed by fd; grown to fit the highest fd ever
 * registered. A fixed cap here used to silently drop registrations for
 * fds >= 1024 — the connection then sat in the conn table forever,
 * unread and unclosable. */
static uint8_t* sFdEv    = NULL;
static int      sFdEvCap = 0;
static MIoHandler sIoHandler = NULL;

/* ensure sFdEv covers `fd`; returns 0 on success. New slots are zeroed. */
static int loop_ev_ensure(int fd) {
    if (fd < sFdEvCap) return 0;
    if (fd >= LOOP_FD_LIMIT) return -1;
    int ncap = sFdEvCap ? sFdEvCap : LOOP_FD_INIT;
    while (ncap <= fd) ncap *= 2;
    uint8_t* grown = (uint8_t*)realloc(sFdEv, (size_t)ncap);
    if (!grown) return -1;
    memset(grown + sFdEvCap, 0, (size_t)(ncap - sFdEvCap));
    sFdEv = grown;
    sFdEvCap = ncap;
    return 0;
}

int loop_init(void) {
#if defined(__linux__)
    sLoopFd = epoll_create1(EPOLL_CLOEXEC);
#elif defined(__APPLE__)
    sLoopFd = kqueue();
#else
    sLoopFd = -1;
#endif
    sIoCount = 0;
    sIoHandler = NULL;
    free(sFdEv);
    sFdEv = NULL;
    sFdEvCap = 0;
    if (sLoopFd >= 0 && loop_ev_ensure(LOOP_FD_INIT - 1) != 0) {
        close(sLoopFd);
        sLoopFd = -1;
        return -1;
    }
    return sLoopFd >= 0 ? 0 : -1;
}

void loop_close(void) {
    if (sLoopFd >= 0) close(sLoopFd);
    sLoopFd = -1;
    sIoCount = 0;
    sIoHandler = NULL;
    free(sFdEv);
    sFdEv = NULL;
    sFdEvCap = 0;
}

uint32_t loop_io_count(void) { return sIoCount; }
void m_loop_set_io_handler(MIoHandler fn) { sIoHandler = fn; }

int loop_add(int fd, unsigned events) {
    if (fd < 0) return -1;
    if (loop_ev_ensure(fd) != 0) return -1;
    if (sFdEv[fd] != 0) return loop_mod(fd, events);
#if defined(__linux__)
    struct epoll_event ev = {0};
    ev.events = (uint32_t)((events & MIKRO_POLL_READ ? EPOLLIN : 0) |
                           (events & MIKRO_POLL_WRITE ? EPOLLOUT : 0) | EPOLLERR | EPOLLHUP);
    ev.data.fd = fd;
    if (epoll_ctl(sLoopFd, EPOLL_CTL_ADD, fd, &ev) != 0) return -1;
#elif defined(__APPLE__)
    struct kevent evs[2];
    int n = 0;
    if (events & MIKRO_POLL_READ)  EV_SET(&evs[n++], fd, EVFILT_READ,  EV_ADD | EV_ENABLE, 0, 0, NULL);
    if (events & MIKRO_POLL_WRITE) EV_SET(&evs[n++], fd, EVFILT_WRITE, EV_ADD | EV_ENABLE, 0, 0, NULL);
    if (n > 0 && kevent(sLoopFd, evs, n, NULL, 0, NULL) != 0) return -1;
#endif
    sFdEv[fd] = (uint8_t)events;
    sIoCount++;
    return 0;
}

int loop_mod(int fd, unsigned events) {
    if (fd < 0) return -1;
    /* re-register from scratch — the table of what was added is ours */
    if (fd < sFdEvCap && sFdEv[fd]) {
#if defined(__linux__)
        epoll_ctl(sLoopFd, EPOLL_CTL_DEL, fd, NULL);
#elif defined(__APPLE__)
        struct kevent del[2];
        int n = 0;
        if (sFdEv[fd] & MIKRO_POLL_READ)  EV_SET(&del[n++], fd, EVFILT_READ,  EV_DELETE, 0, 0, NULL);
        if (sFdEv[fd] & MIKRO_POLL_WRITE) EV_SET(&del[n++], fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
        kevent(sLoopFd, del, n, NULL, 0, NULL); /* best-effort */
#endif
        sFdEv[fd] = 0;
        sIoCount--;
    }
    return loop_add(fd, events);
}

int loop_del(int fd) {
    if (fd < 0) return -1;
    if (fd >= sFdEvCap || !sFdEv[fd]) return 0;
#if defined(__linux__)
    epoll_ctl(sLoopFd, EPOLL_CTL_DEL, fd, NULL);
#elif defined(__APPLE__)
    struct kevent del[2];
    int n = 0;
    if (sFdEv[fd] & MIKRO_POLL_READ)  EV_SET(&del[n++], fd, EVFILT_READ,  EV_DELETE, 0, 0, NULL);
    if (sFdEv[fd] & MIKRO_POLL_WRITE) EV_SET(&del[n++], fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
    kevent(sLoopFd, del, n, NULL, 0, NULL); /* best-effort */
#endif
    sFdEv[fd] = 0;
    sIoCount--;
    return 0;
}

int loop_poll(int timeout_ms, MLoopEvent* out, int maxOut) {
#if defined(__linux__)
    struct epoll_event evs[16];
    if (maxOut > 16) maxOut = 16;
    int n = epoll_wait(sLoopFd, evs, maxOut, timeout_ms);
    for (int i = 0; i < n; i++) {
        out[i].fd = evs[i].data.fd;
        out[i].revents = (int)((evs[i].events & (EPOLLIN | EPOLLERR | EPOLLHUP) ? MIKRO_POLL_READ : 0) |
                               (evs[i].events & EPOLLOUT ? MIKRO_POLL_WRITE : 0));
    }
    return n;
#elif defined(__APPLE__)
    struct kevent evs[16];
    if (maxOut > 16) maxOut = 16;
    struct timespec ts = {.tv_sec = timeout_ms < 0 ? 60 : timeout_ms / 1000,
                          .tv_nsec = timeout_ms < 0 ? 0 : (long)(timeout_ms % 1000) * 1000000L};
    int n = kevent(sLoopFd, NULL, 0, evs, maxOut, timeout_ms < 0 ? NULL : &ts);
    /* kqueue reports one filter per kevent; merge per fd */
    int m = 0;
    for (int i = 0; i < n; i++) {
        int fd = (int)evs[i].ident;
        int ev = (evs[i].filter == EVFILT_READ ? MIKRO_POLL_READ : 0) |
                 (evs[i].filter == EVFILT_WRITE ? MIKRO_POLL_WRITE : 0);
        if (evs[i].flags & (EV_EOF | EV_ERROR)) ev |= MIKRO_POLL_READ;
        int j;
        for (j = 0; j < m; j++)
            if (out[j].fd == fd) { out[j].revents |= ev; break; }
        if (j == m) { out[m].fd = fd; out[m].revents = ev; m++; }
    }
    return m;
#else
    (void)timeout_ms; (void)out; (void)maxOut;
    return 0;
#endif
}

#if defined(__linux__)
#include <sys/mman.h>
#endif

/* ───────────────────── THP self-marking ─────────────────────────────
 * On kernels where THP is "always" (Debian/Ubuntu default on x86_64),
 * khugepaged/migration can account anonymous memory to a process at
 * ~15.9 MB per 10 s with zero fault activity from the process — it's
 * charging untouched private anonymous arena VMAs (mikro's heap arena
 * is reserved up front; the untouched tail gets charged anyway) and
 * never releases them piecemeal. Marking mikro's own private anonymous
 * rw-p VMAs MADV_NOHUGEPAGE makes them ineligible for promotion and
 * accounting; the arena stays a 4 KB-page map and the creep stops.
 * Rate-limited; best-effort; silent; a no-op off Linux. Escape hatch:
 * MIKRO_NO_SELF_NOHUGEPAGE=1 disables the pass (A/B bisects). */
static void m_self_nohuge_pass(void) {
#if defined(__linux__)
    static int64_t sLastNohugeMs = 0;
    if (getenv("MIKRO_NO_SELF_NOHUGEPAGE")) return;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return;
    int64_t now = (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;
    if (sLastNohugeMs != 0 && now - sLastNohugeMs < 15000) return;
    sLastNohugeMs = now;
    FILE* f = fopen("/proc/self/maps", "re");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char tmp[512];
        memcpy(tmp, line, strlen(line) + 1);
        char* save = NULL;
        char* spec = strtok_r(tmp, " \t", &save);     /* "start-end" */
        if (!spec) continue;
        char* dash = strchr(spec, '-');
        if (!dash) continue;
        unsigned long va = strtoul(spec, NULL, 16);
        unsigned long vb = strtoul(dash + 1, NULL, 16);
        if (vb <= va) continue;
        char* perms = strtok_r(NULL, " \t", &save);
        if (!perms || strncmp(perms, "rw-p", 4) != 0) continue;
        /* offset dev inode [pathname] — anonymous maps carry no pathname */
        char* t = strtok_r(NULL, " \t", &save);       /* offset */
        if (!t) continue;
        t = strtok_r(NULL, " \t", &save);             /* dev */
        if (!t) continue;
        t = strtok_r(NULL, " \t", &save);             /* inode */
        if (!t) continue;
        t = strtok_r(NULL, "\n", &save);              /* optional pathname */
        if (t) {
            while (*t == ' ') t++;
            if (*t && t[0] != '[') continue;          /* file-backed */
        }
        (void)madvise((void*)(uintptr_t)va, (size_t)(vb - va), MADV_NOHUGEPAGE);
    }
    fclose(f);
#endif
}

/* Run the loop until nothing can ever fire again: no live (non-unref'd)
 * timers and no registered fds. Uncaught callback exceptions propagate out
 * as uncaught exceptions (the OP_HALT landing pad prints and exits 1). */
void m_loop_run(VM* vm) {
    for (;;) {
        m_self_nohuge_pass(); /* covers VMAs created at boot, any later */
        int jsLive = m_timer_live_count();
        int cLive = m_ctimer_live_count();
        int live = jsLive + cLive;
        if (live == 0 && sIoCount == 0) return;
        int jsTimeout = jsLive > 0 ? m_timer_next_due_ms() : -1;
        int cTimeout = cLive > 0 ? (int)m_ctimer_next_due_ms() : -1;
        int timeout = -1;
        if (jsTimeout >= 0) timeout = jsTimeout;
        if (cTimeout >= 0 && (timeout < 0 || cTimeout < timeout)) timeout = cTimeout;
        MLoopEvent evs[16];
        int n = loop_poll(timeout, evs, 16);
        if (n > 0 && sIoHandler) sIoHandler(vm, evs, n);
        if (jsLive > 0) m_timer_fire_due(vm);
        if (cLive > 0) m_ctimer_fire_due(vm);
        /* safety-net microtask drain: io settles skip direct absorbing
         * boundaries (fetch, dns, imports); their queued reactions run
         * here at batch end so nothing survives a loop iteration */
        if (m_jobs_pending()) m_jobs_drain(vm);
        /* GC safe point: a full batch of callbacks has drained, every
         * C frame has returned, and the value stack is settled — the
         * per-request garbage of this batch is collectible here. The
         * never-mid-callback rule (gc.h) holds by construction. */
        gc_safe_point();
    }
}

/* ───────────────────── C-callback timers (native async deadlines) ───── */

#define CTIMER_MAX 64
#define CTIMER_INVALID (-1)

typedef struct {
    int64_t due;      /* mono ms */
    uint32_t seq;     /* tie-break, (due, seq) firing order — like JS timers */
    int id;           /* caller-visible cancel id */
    int live;
    MLoopCTimerFn fn;
    void* ud;
} MCTimer;

static MCTimer sCTimers[CTIMER_MAX];
static uint32_t sCSeq;
static int sCTimerCounter; /* ids returned to callers; monotonic, wraps */

static int64_t m_ctimer_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;
}

int m_ctimer_add(int64_t in_ms, MLoopCTimerFn fn, void* ud) {
    for (int i = 0; i < CTIMER_MAX; i++) {
        if (sCTimers[i].live) continue;
        sCTimers[i].due = m_ctimer_now_ms() + (in_ms < 0 ? 0 : in_ms);
        sCTimers[i].seq = ++sCSeq;
        sCTimers[i].live = 1;
        sCTimers[i].fn = fn;
        sCTimers[i].ud = ud;
        sCTimerCounter = (sCTimerCounter + 1) & 0x7fffffff;
        if (sCTimerCounter == 0) sCTimerCounter = 1;
        sCTimers[i].id = sCTimerCounter;
        return sCTimerCounter;
    }
    return CTIMER_INVALID;
}

void m_ctimer_cancel(int id) {
    for (int i = 0; i < CTIMER_MAX; i++)
        if (sCTimers[i].live && sCTimers[i].id == id) sCTimers[i].live = 0;
}

int m_ctimer_live_count(void) {
    int n = 0;
    for (int i = 0; i < CTIMER_MAX; i++) if (sCTimers[i].live) n++;
    return n;
}

static int64_t m_ctimer_next_due_ms(void) {
    int64_t best = INT64_MAX;
    int64_t now = m_ctimer_now_ms();
    for (int i = 0; i < CTIMER_MAX; i++) {
        if (!sCTimers[i].live) continue;
        int64_t left = sCTimers[i].due - now;
        if (left < best) best = left;
    }
    if (best == INT64_MAX) return -1;
    return best < 0 ? 0 : (int)best;
}

void m_ctimer_fire_due(VM* vm) {
    int64_t now = m_ctimer_now_ms();
    for (;;) {
        int best = -1;
        for (int i = 0; i < CTIMER_MAX; i++) {
            if (!sCTimers[i].live || sCTimers[i].due > now) continue;
            if (best < 0 ||
                sCTimers[i].due < sCTimers[best].due ||
                (sCTimers[i].due == sCTimers[best].due && sCTimers[i].seq < sCTimers[best].seq))
                best = i;
        }
        if (best < 0) return;
        MLoopCTimerFn fn = sCTimers[best].fn;
        void* ud = sCTimers[best].ud;
        sCTimers[best].live = 0;
        fn(vm, ud);
    }
}
