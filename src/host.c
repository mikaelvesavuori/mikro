#if defined(__APPLE__)
/* Darwin's wait4/rusage.ru_maxrss only exist at _DARWIN_C_FULL —
 * before any system header is read, or the profile headers fall
 * back to the opaque-rusage ANSI subset */
#define _DARWIN_C_SOURCE 1
#elif defined(__linux__)
/* glibc/musl declare wait4 only under _GNU_SOURCE (strict -std=c11
 * otherwise hides it) */
#define _GNU_SOURCE 1
#endif
#include "host.h"
#include "modules.h"
#include "object.h"
#include "timer.h"
#include "loop.h"
#include "url.h"
#include "events.h"
#include "net.h"
#include "fetch.h"
#include "eventsource.h"
#include "ws.h"
#include "stdin.h"
#include "readline.h"
#include "gc.h"
#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(__linux__)
#include <unistd.h>
#endif
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <fcntl.h>
#include "dns.h"
#include "vm.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

/* — global-object tables host.c owns: console, Math, JSON — */

/* the correctly-rounded cbrt port (src/cbrt.c) — the same LLVM-libc
 * implementation node delegates to, replacing the ULP-variable system
 * libcbrt (glibc lands cbrt(27) one ULP off V8/musl/darwin) */
double mikro_cbrt(double x);


/* — the UTF-16 tier's IO boundary (host.c owns console + JSON out) — */

/* — console: node's util.format law —
 *
 * console.log("x %s %d", a, b) processes the first string's known
 * directives against the following args, exactly node's util.format:
 * %s renders (inspect for containers — an array under %s reads
 * `[ 1, 2, 3 ]`, not "1,2,3"), %d is Number(), %i parseInt, %f
 * parseFloat, %j JSON (a cycle prints [Circular], node's fallback),
 * %o/%O inspect, %c consumes-and-ignores (css styling). Inside a
 * walk, %% collapses to one %; unknown directives stay
 * literal (node truth), and args left over after the
 * directives join with spaces like today. A string with no args
 * following never walks — console.log("100%%") prints it whole. A
 * non-string first arg joins everything, as ever. */

/* %i is node's parseInt — number prefix only, radix auto-detected:
 * "3.7" stops at '.', "1e3" stops at 'e' (radix 10 kills the
 * exponent), "0x1A" reads hex (the auto radix), "+-3" is NaN
 * (a second sign ends the number). */
static double fmt_parse_int(MString* s) {
    char* c = m_str_utf8dup(s);
    char* p = c;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' ||
           *p == '\f' || *p == '\v') p++;
    int neg = 0;
    if (*p == '+' || *p == '-') { neg = (*p == '-'); p++; }
    double v = 0;
    int any = 0;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        for (p += 2; *p; p++) {
            int d;
            if (*p >= '0' && *p <= '9') d = *p - '0';
            else if (*p >= 'a' && *p <= 'f') d = *p - 'a' + 10;
            else if (*p >= 'A' && *p <= 'F') d = *p - 'A' + 10;
            else break;
            v = v * 16 + d;
            any = 1;
        }
    } else {
        for (; *p >= '0' && *p <= '9'; p++) {
            v = v * 10 + (*p - '0');
            any = 1;
        }
    }
    free(c);
    if (!any) return 0.0 / 0.0;
    return neg ? -v : v;
}

/* %f is node's parseFloat — a decimal prefix ("0x1A" is 0, not hex),
 * the exponent counts only when digits came before it, Infinity
 * spelled out, and strtod handles the rest. */
static double fmt_parse_float(MString* s) {
    char* c = m_str_utf8dup(s);
    char* p = c;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' ||
           *p == '\f' || *p == '\v') p++;
    int neg = 0;
    if (*p == '+' || *p == '-') { neg = (*p == '-'); p++; }
    if (strncmp(p, "Infinity", 8) == 0) {
        free(c);
        return neg ? -INFINITY : INFINITY;
    }
    char* start = p;
    int digits = 0;
    while (*p >= '0' && *p <= '9') { p++; digits = 1; }
    if (*p == '.') {
        p++;
        while (*p >= '0' && *p <= '9') { p++; digits = 1; }
    }
    if (!digits) {
        free(c);
        return 0.0 / 0.0;
    }
    if (*p == 'e' || *p == 'E') {
        char* q = p + 1;
        if (*q == '+' || *q == '-') q++;
        if (*q >= '0' && *q <= '9') {
            for (q++; *q >= '0' && *q <= '9'; q++) {}
            p = q;
        }
    }
    *p = 0; /* the dup'd buffer: terminate the valid prefix */
    double v = strtod(start, NULL);
    free(c);
    return neg ? -v : v;
}

/* — the shared format sink : console and util.format render
 * through one byte buffer; console writes it plus a newline, the
 * node:util format() returns it as a string. The sink's byte law is
 * fput_str's: strings take the boundary encode (lone surrogates ->
 * EF BF BD, node's writer law). */
typedef struct FmtOut {
    char* buf;
    size_t len, cap;
} FmtOut;

static void fo_raw(FmtOut* o, const char* s, size_t n) {
    if (o->len + n > o->cap) {
        size_t cap = o->cap ? o->cap : 512;
        while (o->len + n > cap) cap *= 2;
        o->buf = realloc(o->buf, cap);
        if (!o->buf) m_fatal("out of memory");
        o->cap = cap;
    }
    memcpy(o->buf + o->len, s, n);
    o->len += n;
}
static void fo_lit(FmtOut* o, const char* s) { fo_raw(o, s, strlen(s)); }
static void fo_char(FmtOut* o, char c) { fo_raw(o, &c, 1); }
static void fo_str(FmtOut* o, MString* s) {
    /* the boundary encode; the buffer frees at the sink */
    uint32_t n = 0;
    char* b = m_string_utf8(s, &n);
    fo_raw(o, b, n);
    free(b);
}

/* the print-domain number law: console and every format
 * directive render -0 signed ("-0", inspect's law), while ToString
 * keeps "0" — String(-0) and (-0).toString() stay byte-true. */
static void print_number(double d, FmtOut* out) {
    if (d == 0 && signbit(d)) {
        fo_lit(out, "-0");
        return;
    }
    fo_str(out, m_number_string(d));
}

/* the value rendered by %s: strings raw, everything else the way
 * the leftover loop renders (inspect for containers) */
static int fmt_is_directive(MString* s, uint32_t i, char* which) {
    if (i + 1 >= s->len || s->units[i] != '%') return 0;
    uint16_t c = s->units[i + 1];
    if (c == 's' || c == 'd' || c == 'i' || c == 'f' || c == 'j' ||
        c == 'o' || c == 'O' || c == 'c') {
        *which = (char)c;
        return 1;
    }
    return 0;
}

static void print_one(VM* vm, MValue v, FmtOut* out) {
    if (m_is_string(v)) {
        fo_str(out, m_as_string(v));
    } else if (m_is_number(v)) {
        print_number(m_as_double(v), out);
    } else if (m_is_obj(v) || m_is_arr(v) || m_is_fn(v) ||
               m_is_set(v) || m_is_map(v) || m_is_promise(v)) {
        fo_str(out, m_inspect(vm, v));
    } else if (v == M_UNDEFINED) {
        fo_lit(out, "undefined");
    } else if (v == M_NULL) {
        fo_lit(out, "null");
    } else if (v == M_TRUE) {
        fo_lit(out, "true");
    } else if (v == M_FALSE) {
        fo_lit(out, "false");
    } else if (m_is_sym(v)) {
        /* node prints the explicit-tag form — Symbol(desc) / Symbol() */
        MString* sv = m_value_string(v);
        fo_str(out, sv);
    }
}

/* the util.format law: with a first-arg string and at
 * least one following arg, the string walks as a format — %s/%d/%i/%f/
 * %j/%o/%O/%c substitute, %% collapses to one %; leftover args join
 * with spaces. With no following arg the string passes as-is
 * ("100%%" stays whole — the walk never runs), and a lone-string
 * console.log therefore prints verbatim. Format strings render
 * through the boundary encode (non-ASCII spans keep their UTF-8 —
 * node prints "hé1" for console.log("hé%s", 1)). No trailing newline here — the
 * callers own tail bytes. */
static void fmt_emit(VM* vm, MValue* args, uint32_t argc, FmtOut* out) {
    uint32_t i = 0;
    if (argc > 1 && m_is_string(args[0])) {
        MString* fmt = m_as_string(args[0]);
        uint32_t next = 1; /* the first unconsumed substitution arg */
        /* the literal spans flush through the boundary encode */
        uint16_t* span = malloc((size_t)fmt->len * sizeof(uint16_t) + 2);
        if (!span) m_fatal("out of memory");
        uint32_t sl = 0;
#define FMT_SPAN_FLUSH() \
        do {                                              \
            if (sl) {                                     \
                fo_str(out, m_string_units(span, sl));    \
                sl = 0;                                   \
            }                                             \
        } while (0)
        for (uint32_t k = 0; k < fmt->len; k++) {
            char which = 0;
            if (!fmt_is_directive(fmt, k, &which)) {
                if (fmt->units[k] == '%' && k + 1 < fmt->len &&
                    fmt->units[k + 1] == '%') {
                    /* %% collapses inside the walk:
                     * console.log("%s %%", 1) -> "1 %") */
                    FMT_SPAN_FLUSH();
                    fo_char(out, '%');
                    k++;
                    continue;
                }
                span[sl++] = fmt->units[k];
                continue;
            }
            k++; /* past the directive letter */
            if (which == 'c') { if (next < argc) next++; continue; }
            if (next >= argc) { /* no arg: the directive stays literal */
                FMT_SPAN_FLUSH();
                fo_char(out, '%');
                fo_char(out, which);
                continue;
            }
            FMT_SPAN_FLUSH();
            MValue a = args[next++];
            if (which == 's') {
                print_one(vm, a, out);
            } else if (which == 'd') {
                /* node prints NaN for a symbol (the formatter catches
                 * the conversion) — the lenient twin, not the throw */
                print_number(m_to_number_value_slow(a), out);
            } else if (which == 'i') {
                print_number(fmt_parse_int(m_value_string(a)), out);
            } else if (which == 'f') {
                print_number(fmt_parse_float(m_value_string(a)), out);
            } else if (which == 'j') {
                int threw = 0;
                MValue jv = m_call_absorbing(
                    vm, m_fn_value(m_native_fn_at(
                            vm, m_registry_offset(MREG_JSON, 1))), a, &threw);
                if (threw)
                    fo_lit(out, "[Circular]"); /* node's %j cycle fallback */
                else if (jv == M_UNDEFINED)
                    fo_lit(out, "undefined"); /* JSON.stringify(undefined) is undefined — node prints "undefined" */
                else
                    fo_str(out, m_as_string(jv));
            } else { /* %o / %O */
                fo_str(out, m_inspect(vm, a));
            }
        }
        FMT_SPAN_FLUSH();
        free(span);
        i = next;
    }
    /* the leftover args (or every arg, non-format path) */
    for (; i < argc; i++) {
        if (i) fo_char(out, ' ');
        print_one(vm, args[i], out);
    }
}

static void print_args(VM* vm, MValue* args, uint32_t argc, FILE* out) {
    FmtOut o = {0};
    fmt_emit(vm, args, argc, &o);
    if (o.buf) {
        fwrite(o.buf, 1, o.len, out);
        free(o.buf);
    }
    fputc('\n', out);
}

/* — performance: the perf_hooks global. now() is ms (fractional) off a
 * monotonic clock; timeOrigin (epoch ms, planted by the process patch in
 * vm-boot.c) makes `performance.now()` measure process lifetime — the
 * same law Node documents for its origin. No marks/measures yet (B-tier). */
double perf_origin_ms = -1.0; /* shared with the vm-boot process patch */
void m_host_perf_boot(double bootMonoMs) { perf_origin_ms = bootMonoMs; }
static double perf_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}
static MValue native_performance_now(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    /* now() counts from timeOrigin — the process-boot constants pair */
    if (perf_origin_ms < 0.0) perf_origin_ms = perf_mono_ms() - 0.0;
    return m_number_value(perf_mono_ms() - perf_origin_ms);
}
static const MNativeEntry kPerformanceNatives[] = {
    {"now", native_performance_now},
};
const MNativeEntry* m_performance_natives(uint32_t* count) {
    *count = sizeof kPerformanceNatives / sizeof kPerformanceNatives[0];
    return kPerformanceNatives;
}

/* node:util format — the same law without the newline (a line is a
 * console concern), returning the string */
static MValue native_util_format(VM* vm, MValue thisv, MValue* args,
                                 uint32_t argc) {
    (void)thisv;
    FmtOut o = {0};
    fmt_emit(vm, args, argc, &o);
    MString* s = o.buf ? m_string_new(o.buf, (uint32_t)o.len)
                       : m_string_new("", 0);
    free(o.buf);
    return m_ptr_value(s);
}

static const MNativeEntry kUtilNatives[] = {
    {"format", native_util_format},
};
const MNativeEntry* m_util_natives(uint32_t* count) {
    *count = sizeof kUtilNatives / sizeof kUtilNatives[0];
    return kUtilNatives;
}

/* — console group indent: console is single-line; groups prefix every
 * log/error line with two spaces per open group — */
static uint32_t sConsoleGroupDepth = 0;
static void console_prefix(FILE* out) {
    for (uint32_t i = 0; i < sConsoleGroupDepth; i++) fwrite("  ", 2, 1, out);
}

static MValue native_console_log(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    console_prefix(stdout);
    print_args(vm, args, argc, stdout);
    fflush(stdout); /* a serving process must not sit on buffered logs */
    return M_UNDEFINED;
}

/* process.stdout.write — the packages'
 * echo channel (mikrolog writes every formatted log line through it);
 * verbatim writes (no console inspection, no added newline), a flush
 * per write, node's boolean-back */
static MValue native_process_stdout_write(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    (void)vm; (void)thisv;
    if (argc < 1) return M_TRUE;
    if (m_is_buffer(args[0])) { /* a Buffer chunk writes its bytes */
        MString* d = m_as_buffer(args[0])->data;
        fwrite(d->units, 1, d->len, stdout);
        fflush(stdout);
        return M_TRUE;
    }
    MString* s = m_value_string(args[0]);
    char* u8 = m_str_utf8dup(s);
    fwrite(u8, 1, strlen(u8), stdout);
    free(u8);
    fflush(stdout);
    return M_TRUE;
}

static MValue native_process_stderr_write(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    (void)vm; (void)thisv;
    if (argc < 1) return M_TRUE;
    if (m_is_buffer(args[0])) {
        MString* d = m_as_buffer(args[0])->data;
        fwrite(d->units, 1, d->len, stderr);
        fflush(stderr);
        return M_TRUE;
    }
    MString* s = m_value_string(args[0]);
    char* u8 = m_str_utf8dup(s);
    fwrite(u8, 1, strlen(u8), stderr);
    free(u8);
    fflush(stderr);
    return M_TRUE;
}

static MValue native_console_error(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    console_prefix(stderr);
    print_args(vm, args, argc, stderr);
    fflush(stderr);
    return M_UNDEFINED;
}

/* — console compat additions (0.1.7) —
 * assert, time/timeLog/timeEnd, count/countReset, trace, group(s),
 * clear, dir. (console_prefix lives up with native_console_log.) */

/* render one value to a fresh buffer — the table's cell law */
static char* fmt_cell(VM* vm, MValue v, uint32_t* lenOut) {
    FmtOut o = {0};
    print_one(vm, v, &o);
    char* buf = malloc(o.len + 1);
    if (buf) { memcpy(buf, o.buf ? o.buf : "", o.len); buf[o.len] = '\0'; }
    free(o.buf);
    if (lenOut) *lenOut = (uint32_t)o.len;
    return buf ? buf : strdup("");
}

static MValue native_console_assert(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    int pass = (argc >= 1 && m_truthy(args[0]));
    if (pass) return M_UNDEFINED;
    FmtOut o = {0};
    fo_lit(&o, "Assertion failed");
    if (argc > 1) {
        fo_lit(&o, ": ");
        fmt_emit(vm, args + 1, argc - 1, &o);
    }
    if (o.buf) { fwrite(o.buf, 1, o.len, stderr); free(o.buf); }
    fputc('\n', stderr);
    fflush(stderr);
    return M_UNDEFINED;
}

#define CONSOLE_TRACK_MAX 32
typedef struct { char name[64]; double stamp; uint32_t count; } ConsoleTrack;
static ConsoleTrack sConsoleTrack[CONSOLE_TRACK_MAX];
static uint32_t sConsoleTrackLen = 0;
static bool console_track_find(const char* name, uint32_t* idx, int create) {
    for (uint32_t i = 0; i < sConsoleTrackLen; i++)
        if (!strcmp(sConsoleTrack[i].name, name)) { if (idx) *idx = i; return true; }
    if (!create || sConsoleTrackLen >= CONSOLE_TRACK_MAX) return false;
    if (idx) *idx = sConsoleTrackLen;
    size_t n = strlen(name);
    if (n >= sizeof sConsoleTrack[0].name) n = sizeof sConsoleTrack[0].name - 1;
    memcpy(sConsoleTrack[sConsoleTrackLen].name, name, n);
    sConsoleTrack[sConsoleTrackLen].name[n] = '\0';
    sConsoleTrack[sConsoleTrackLen].stamp = 0;
    sConsoleTrack[sConsoleTrackLen].count = 0;
    sConsoleTrackLen++;
    return true;
}
static const char* console_track_name(VM* vm, MValue* args, uint32_t argc,
                                      uint32_t* consumed) {
    (void)vm;
    static char buf[64];
    const char* name = "default";
    if (argc >= 1 && m_is_string(args[0])) {
        char* u8 = m_str_utf8dup((MString*)m_as_ptr(args[0]));
        strncpy(buf, u8, sizeof buf - 1);
        buf[sizeof buf - 1] = '\0';
        free(u8);
        name = buf;
        *consumed = 1;
    } else {
        strncpy(buf, "default", sizeof buf);
        *consumed = 0;
    }
    return name;
}
static void console_track_ms(const char* label, uint64_t deltaMs,
                             const char* suffix, VM* vm,
                             MValue* args, uint32_t argc, uint32_t consumed) {
    FmtOut o = {0};
    char head[160];
    snprintf(head, sizeof head, "%s: %llu.%03llums", label,
             (unsigned long long)(deltaMs / 1000),
             (unsigned long long)(deltaMs % 1000));
    fo_lit(&o, head);
    if (suffix && argc > consumed) {
        fo_lit(&o, " ");
        fmt_emit(vm, args + consumed, argc - consumed, &o);
    }
    if (o.buf) { fwrite(o.buf, 1, o.len, stdout); free(o.buf); }
    fputc('\n', stdout);
    fflush(stdout);
}
static void mono_ms_now(struct timespec* ts) { clock_gettime(CLOCK_MONOTONIC, ts); }
static uint64_t mono_ms_diff(const struct timespec* a, const struct timespec* b) {
    int64_t ds = (int64_t)(b->tv_sec - a->tv_sec);
    int64_t dn = (int64_t)b->tv_nsec - (int64_t)a->tv_nsec;
    if (dn < 0) { dn += 1000000000LL; ds -= 1; }
    return (uint64_t)(ds * 1000 + dn / 1000000);
}

static MValue native_console_time(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    uint32_t consumed = 0;
    const char* name = console_track_name(vm, args, argc, &consumed);
    uint32_t idx = 0;
    if (!console_track_find(name, &idx, 1)) {
        fprintf(stderr, "console.time: timer table full (%d)\n", CONSOLE_TRACK_MAX);
        return M_UNDEFINED;
    }
    struct timespec ts;
    mono_ms_now(&ts);
    sConsoleTrack[idx].stamp = (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
    return M_UNDEFINED;
}
static MValue time_finish(VM* vm, MValue* args, uint32_t argc, int end) {
    uint32_t consumed = 0;
    const char* name = console_track_name(vm, args, argc, &consumed);
    uint32_t idx = 0;
    if (!console_track_find(name, &idx, 0) || sConsoleTrack[idx].stamp == 0)
        return M_UNDEFINED; /* untimed label: silently ignore, like Node */
    struct timespec now;
    mono_ms_now(&now);
    double start = sConsoleTrack[idx].stamp;
    struct timespec st;
    st.tv_sec = (time_t)(start / 1000.0);
    st.tv_nsec = (long)((start - (double)st.tv_sec * 1000.0) * 1e6);
    uint64_t delta = mono_ms_diff(&st, &now);
    if (end) {
        sConsoleTrack[idx].stamp = 0;
        console_track_ms(name, delta, NULL, NULL, NULL, 0, 0);
    } else {
        console_track_ms(name, delta, "x", vm, args, argc, consumed);
    }
    return M_UNDEFINED;
}
static MValue native_console_time_end(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    return time_finish(vm, args, argc, 1);
}
static MValue native_console_time_log(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    return time_finish(vm, args, argc, 0);
}

static MValue native_console_count(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    uint32_t consumed = 0;
    const char* name = console_track_name(vm, args, argc, &consumed);
    uint32_t idx = 0;
    if (!console_track_find(name, &idx, 1)) return M_UNDEFINED;
    sConsoleTrack[idx].count++;
    char buf[128];
    snprintf(buf, sizeof buf, "%s: %u\n", name, sConsoleTrack[idx].count);
    fwrite(buf, 1, strlen(buf), stdout);
    fflush(stdout);
    return M_UNDEFINED;
}
static MValue native_console_count_reset(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    uint32_t consumed = 0;
    const char* name = console_track_name(vm, args, argc, &consumed);
    uint32_t idx = 0;
    if (console_track_find(name, &idx, 0)) sConsoleTrack[idx].count = 0;
    return M_UNDEFINED;
}

static MValue native_console_trace(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    FmtOut o = {0};
    fo_lit(&o, "Trace");
    if (argc >= 1) {
        fo_lit(&o, ": ");
        fmt_emit(vm, args, argc, &o);
    }
    if (o.buf) { fwrite(o.buf, 1, o.len, stderr); free(o.buf); }
    fputc('\n', stderr); /* no frame lines — the engine has no stack walk */
    fflush(stderr);
    return M_UNDEFINED;
}

static MValue native_console_group(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc >= 1) { console_prefix(stdout); print_args(vm, args, argc, stdout); }
    if (sConsoleGroupDepth < 64) sConsoleGroupDepth++;
    return M_UNDEFINED;
}
static MValue native_console_group_collapsed(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    return native_console_group(vm, thisv, args, argc);
}
static MValue native_console_group_end(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    if (sConsoleGroupDepth > 0) sConsoleGroupDepth--;
    return M_UNDEFINED;
}

static MValue native_console_clear(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    if (isatty(STDOUT_FILENO)) { fwrite("\x1b[2J\x1b[0f", 6, 1, stdout); fflush(stdout); }
    return M_UNDEFINED;
}

static MValue native_console_dir(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    console_prefix(stdout);
    if (argc >= 1) {
        char* cell = fmt_cell(vm, args[0], NULL);
        fwrite(cell, 1, strlen(cell), stdout);
        free(cell);
    }
    fputc('\n', stdout);
    fflush(stdout);
    return M_UNDEFINED;
}

/* table: union of string keys over the first 256 rows (cap 6 cols);
 * scalar cells print bare, container cells print their inspect; columns
 * are two-space separated and padded to the widest cell — aligned but
 * borderless (mikro's single-line console law; not node's box grid) */
#define TABLE_COLS 6
#define TABLE_ROWS 256
static MValue native_console_table(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc < 1) return M_UNDEFINED;
    MValue v = args[0];
    console_prefix(stdout);
    if (!m_is_arr(v)) {
        char* cell = fmt_cell(vm, v, NULL);
        fwrite(cell, 1, strlen(cell), stdout);
        free(cell);
        fputc('\n', stdout);
        fflush(stdout);
        return M_UNDEFINED;
    }
    MArray* a = m_as_arr(v);
    uint32_t rows = a->len > TABLE_ROWS ? TABLE_ROWS : a->len;
    /* union of keys, first-seen order — via Object.keys through the
     * native absorb boundary (the same lane %j rides for JSON.stringify) */
    char keys[TABLE_COLS][48];
    uint32_t nkeys = 0;
    memset(keys, 0, sizeof keys);
    uint32_t keysSeg = m_registry_offset(MREG_OBJECT, 0); /* Object.keys */
    for (uint32_t i = 0; i < rows && nkeys < TABLE_COLS; i++) {
        MValue item = a->items[i];
        if (!m_is_obj(item)) continue;
        int threw = 0;
        MValue kv = m_call_absorbing(vm,
            m_fn_value(m_native_fn_at(vm, keysSeg)), item, &threw);
        if (threw || !m_is_arr(kv)) continue;
        MArray* karr = m_as_arr(kv);
        for (uint32_t j = 0; j < karr->len && nkeys < TABLE_COLS; j++) {
            if (!m_is_string(karr->items[j])) continue;
            char* nm = m_str_utf8dup((MString*)m_as_ptr(karr->items[j]));
            int seen = 0;
            for (uint32_t q = 0; q < nkeys; q++)
                if (!strcmp(keys[q], nm)) { seen = 1; break; }
            if (!seen) {
                strncpy(keys[nkeys], nm, sizeof keys[0] - 1);
                keys[nkeys][sizeof keys[0] - 1] = '\0';
                nkeys++;
            }
            free(nm);
        }
    }
    /* column widths */
    uint32_t width[TABLE_COLS + 1] = {0};
    /* header widths */
    for (uint32_t q = 0; q < nkeys; q++) {
        uint32_t w = (uint32_t)strlen(keys[q]);
        if (w > width[q + 1]) width[q + 1] = w;
    }
    /* index col width */
    {
        char ib[24];
        snprintf(ib, sizeof ib, "%u", rows ? rows - 1 : 0);
        width[0] = (uint32_t)strlen(ib) < 6 ? 6 : (uint32_t)strlen(ib);
    }
    /* row widths */
    for (uint32_t i = 0; i < rows; i++) {
        for (uint32_t q = 0; q < nkeys; q++) {
            MValue item = a->items[i];
            if (!m_is_obj(item)) continue;
            MValue cell = m_object_get(m_as_obj(item),
                m_ptr_value(m_string_ascii(keys[q])));
            char* cellStr = fmt_cell(vm, cell, NULL);
            uint32_t w = (uint32_t)strlen(cellStr);
            if (w > width[q + 1]) width[q + 1] = w;
            free(cellStr);
        }
    }
    /* print */
    char line[1024];
    uint32_t pos = 0;
    pos += snprintf(line + pos, sizeof line - pos, "%*s  ", (int)width[0], "(index)");
    for (uint32_t q = 0; q < nkeys; q++) {
        pos += snprintf(line + pos, sizeof line - pos, "%-*s  ", (int)width[q + 1], keys[q]);
        if (pos >= sizeof line) break;
    }
    fwrite(line, 1, strlen(line), stdout); fputc('\n', stdout);
    for (uint32_t i = 0; i < rows; i++) {
        pos = 0;
        char ib[24];
        snprintf(ib, sizeof ib, "%u", i);
        pos += snprintf(line + pos, sizeof line - pos, "%*s  ", (int)width[0], ib);
        for (uint32_t q = 0; q < nkeys && pos < sizeof line; q++) {
            MValue item = a->items[i];
            MValue cell = M_UNDEFINED;
            if (m_is_obj(item))
                cell = m_object_get(m_as_obj(item), m_ptr_value(m_string_ascii(keys[q])));
            char* cellStr = fmt_cell(vm, cell, NULL);
            pos += snprintf(line + pos, sizeof line - pos, "%-*s  ", (int)width[q + 1], cellStr);
            free(cellStr);
        }
        fwrite(line, 1, strlen(line), stdout); fputc('\n', stdout);
    }
    fflush(stdout);
    return M_UNDEFINED;
}

static const MNativeEntry kConsoleNatives[] = {
    {"log", native_console_log},    {"info", native_console_log},
    {"debug", native_console_log},  /* node: debug aliases log (stdout) */
    {"warn", native_console_error}, {"error", native_console_error},
    {"assert", native_console_assert},
    {"time", native_console_time},
    {"timeLog", native_console_time_log},
    {"timeEnd", native_console_time_end},
    {"count", native_console_count},
    {"countReset", native_console_count_reset},
    {"trace", native_console_trace},
    {"group", native_console_group},
    {"groupCollapsed", native_console_group_collapsed},
    {"groupEnd", native_console_group_end},
    {"clear", native_console_clear},
    {"dir", native_console_dir},
    {"table", native_console_table},
};

/* the process stream writers (wired onto the stdout/stderr
 * objects the vm.c process-patch block builds; the entries never
 * surface as process-object own names) */
/* — node:module: the import-satisfier segment.
 * createRequire exists so the esbuild bundles that reference it parse
 * and load (mikrolog lazy-requires aws-metadata-utils only if that
 * provider is chosen); calling the returned require refuses loudly —
 * CJS resolution is territory. isBuiltin answers the table. */
static MValue native_module_require_impl(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    (void)thisv;
    const char* spec = "(unknown)";
    char* scratch = NULL;
    if (argc > 0) {
        scratch = m_str_utf8dup(m_value_string(args[0]));
        spec = scratch;
    }
    m_throw_named(vm, "Error",
                  "require('%s') is not in the Mikro profile (no CommonJS "
                  "resolution; the bundle embeds everything)",
                  spec);
    return M_UNDEFINED;
}

static MValue native_module_create_require(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    (void)thisv; (void)args; (void)argc;
    uint32_t base = m_registry_offset(MREG_MODULE_PACKAGE, 2);
    MFn* fn = m_native_fn_at(vm, base);
    m_native_fn_set_name(fn, "require");
    return m_fn_value(fn);
}

static MValue native_module_is_builtin(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    (void)vm;
    (void)thisv;
    if (argc < 1) return M_FALSE;
    char* spec = m_str_utf8dup(m_value_string(args[0]));
    int idx = m_module_index_n(spec, (uint32_t)strlen(spec));
    free(spec);
    return idx >= 0 ? M_TRUE : M_FALSE;
}

static const MNativeEntry kModulePackageNatives[] = {
    {"createRequire", native_module_create_require},
    {"isBuiltin", native_module_is_builtin},
    {"requireImpl", native_module_require_impl}, /* hidden: the thrower */
};

/* the process stream writers (wired onto the stdout/stderr
 * objects the vm.c process-patch block builds; the entries never
 * surface as process-object own names) */
static const MNativeEntry kProcessStreamsNatives[] = {
    {"stdoutWrite", native_process_stdout_write},
    {"stderrWrite", native_process_stderr_write},
};

/* — Math — */

static MValue math1(VM* vm, double (*fn)(double), MValue* args, uint32_t argc) {
    double x = argc > 0 ? m_to_number_value(vm, args[0]) : NAN;
    return m_number_value(fn(x));
}

static MValue native_math_abs(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; return math1(vm, fabs, args, argc);
}
static MValue native_math_ceil(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; return math1(vm, ceil, args, argc);
}
static MValue native_math_floor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; return math1(vm, floor, args, argc);
}
static MValue native_math_trunc(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; return math1(vm, trunc, args, argc);
}
static MValue native_math_sqrt(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; return math1(vm, sqrt, args, argc);
}
static MValue native_math_sign(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    double x = argc > 0 ? m_to_number_value(vm, args[0]) : NAN;
    return m_number_value(isnan(x) ? NAN : x == 0 ? x : x < 0 ? -1.0 : 1.0);
}
static MValue native_math_round(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    /* spec: half-way cases round toward +infinity (-2.5 -> -2, 2.5 -> 3);
     * the -0/-half signs keep their zero (node: round(-0) === -0,
     * round(-0.5) === -0) */
    double x = argc > 0 ? m_to_number_value(vm, args[0]) : NAN;
    if (isnan(x) || isinf(x)) return m_number_value(x);
    if (x == 0.0) return m_number_value(x); /* keeps -0 */
    /* the spec's halfway-toward-+∞ rule, computed exactly: floor(x+0.5)
     * rounds across the boundary wrong (0.49999999999999994 + 0.5 === 1
     * in IEEE) and floor(MAX_SAFE+0.5) doubles the integer — compare the
     * fraction instead */
    double r = floor(x);
    double frac = x - r;
    double out = (frac >= 0.5) ? r + 1.0 : r;
    if (out == 0.0 && signbit(x)) out = -0.0;
    return m_number_value(out);
}
static MValue native_math_log(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)argc;
    return m_number_value(log(m_to_number_value(vm, args[0])));
}

static MValue native_math_pow(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    double x = argc > 0 ? m_to_number_value(vm, args[0]) : NAN;
    double y = argc > 1 ? m_to_number_value(vm, args[1]) : NAN;
    /* the shared spec order (OP_POW rides the same helper) */
    return m_number_value(m_spec_pow(x, y));
}
static MValue native_math_min(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    double r = INFINITY;
    int sawNegZero = 0, sawNan = 0;
    for (uint32_t i = 0; i < argc; i++) {
        /* spec: every argument is ToNumber'd (in order) before the
         * reduction — a leading NaN never skips a later coercion */
        double d = m_to_number_value(vm, args[i]);
        if (isnan(d)) { sawNan = 1; continue; }
        if (d == 0.0 && signbit(d)) sawNegZero = 1;
        if (d < r) r = d;
    }
    if (sawNan) return m_number_value(NAN);
    if (r == 0.0) return m_number_value(sawNegZero ? -0.0 : 0.0);
    return m_number_value(r);
}
static MValue native_math_max(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    double r = -INFINITY;
    int sawPosZero = 0, sawNan = 0;
    for (uint32_t i = 0; i < argc; i++) {
        /* spec: every argument is ToNumber'd (in order) before the
         * reduction — a leading NaN never skips a later coercion */
        double d = m_to_number_value(vm, args[i]);
        if (isnan(d)) { sawNan = 1; continue; }
        if (d == 0.0 && !signbit(d)) sawPosZero = 1;
        if (d > r) r = d;
    }
    if (sawNan) return m_number_value(NAN);
    if (r == 0.0) return m_number_value(sawPosZero ? 0.0 : -0.0);
    return m_number_value(r);
}
static MValue native_math_random(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    /* unseeded rand(): deterministic per-run sequence, fine for the profile */
    return m_number_value((double)rand() / ((double)RAND_MAX + 1.0));
}

static MValue native_math_hypot(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    /* node: Infinity anywhere wins over NaN (spec: an infinite argument
     * answers +Infinity even beside NaN). ToNumber runs once per arg,
     * single pass, order preserved */
    int inf = 0, nan_ = 0;
    double sum = 0.0;
    for (uint32_t i = 0; i < argc; i++) {
        double d = m_to_number_value(vm, args[i]);
        if (isinf(d)) inf = 1;
        else if (isnan(d)) nan_ = 1;
        else sum += d * d;
    }
    if (inf) return m_number_value(INFINITY);
    if (nan_) return m_number_value(NAN);
    return m_number_value(sqrt(sum)); /* the +0 result keeps 2's sign class */
}
static MValue native_math_cbrt(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc < 1) return m_number_value(NAN);
    return m_number_value(mikro_cbrt(m_to_number_value(vm, args[0])));
}
static MValue native_math_atan2(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    double y = argc > 0 ? m_to_number_value(vm, args[0]) : NAN;
    double x = argc > 1 ? m_to_number_value(vm, args[1]) : NAN;
    return m_number_value(atan2(y, x));
}
static MValue native_math_clz32(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    double d = argc > 0 ? m_to_number_value(vm, args[0]) : 0;
    if (isnan(d) || isinf(d)) d = 0;
    uint32_t u = (uint32_t)(int64_t)fmod(trunc(d), 4294967296.0);
    int n = 0;
    for (int k = 31; k >= 0; k--)
        if (!(u >> k & 1u)) n++; else break;
    return m_number_value((double)n);
}
/* Math.fround — the Float32 round-trip (demanded by the
 * typed-array tier's element conversion and its corpus pin) */
static MValue native_math_fround(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    double d = argc > 0 ? m_to_number_value(vm, args[0]) : NAN;
    return m_number_value((double)(float)d);
}
static MValue native_math_imul(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    double a = argc > 0 ? m_to_number_value(vm, args[0]) : 0;
    double b = argc > 1 ? m_to_number_value(vm, args[1]) : 0;
    uint32_t ua = (uint32_t)(int64_t)fmod(trunc(isnan(a) ? 0 : a), 4294967296.0);
    uint32_t ub = (uint32_t)(int64_t)fmod(trunc(isnan(b) ? 0 : b), 4294967296.0);
    return m_number_value((double)(int32_t)(ua * ub));
}

/* ES2015 Math additions: every one a thin libm wrapper with the
 * argument coerced exactly once, like the rest of the table. Spec
 * domain laws (asin domain, atanh range) ride libm's NaN returns */
static MValue native_math_acos(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)argc; return m_number_value(acos(m_to_number_value(vm, args[0])));
}
static MValue native_math_acosh(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)argc; return m_number_value(acosh(m_to_number_value(vm, args[0])));
}
static MValue native_math_asin(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)argc; return m_number_value(asin(m_to_number_value(vm, args[0])));
}
static MValue native_math_asinh(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)argc; return m_number_value(asinh(m_to_number_value(vm, args[0])));
}
static MValue native_math_atan(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)argc; return m_number_value(atan(m_to_number_value(vm, args[0])));
}
static MValue native_math_atanh(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)argc; return m_number_value(atanh(m_to_number_value(vm, args[0])));
}
static MValue native_math_cos(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)argc; return m_number_value(cos(m_to_number_value(vm, args[0])));
}
static MValue native_math_cosh(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)argc; return m_number_value(cosh(m_to_number_value(vm, args[0])));
}
static MValue native_math_exp(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)argc; return m_number_value(exp(m_to_number_value(vm, args[0])));
}
static MValue native_math_expm1(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)argc; return m_number_value(expm1(m_to_number_value(vm, args[0])));
}
static MValue native_math_log10(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)argc; return m_number_value(log10(m_to_number_value(vm, args[0])));
}
static MValue native_math_log1p(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)argc; return m_number_value(log1p(m_to_number_value(vm, args[0])));
}
static MValue native_math_log2(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)argc; return m_number_value(log2(m_to_number_value(vm, args[0])));
}
static MValue native_math_sin(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)argc; return m_number_value(sin(m_to_number_value(vm, args[0])));
}
static MValue native_math_sinh(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)argc; return m_number_value(sinh(m_to_number_value(vm, args[0])));
}
static MValue native_math_tan(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)argc; return m_number_value(tan(m_to_number_value(vm, args[0])));
}
static MValue native_math_tanh(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)argc; return m_number_value(tanh(m_to_number_value(vm, args[0])));
}

static const MNativeEntry kMathNatives[] = {
    {"abs", native_math_abs},     {"ceil", native_math_ceil},
    {"floor", native_math_floor}, {"trunc", native_math_trunc},
    {"sqrt", native_math_sqrt},   {"sign", native_math_sign},
    {"round", native_math_round}, {"pow", native_math_pow},
    {"min", native_math_min},     {"max", native_math_max},
    {"random", native_math_random}, {"log", native_math_log},
    {"hypot", native_math_hypot}, {"cbrt", native_math_cbrt},
    {"atan2", native_math_atan2}, {"clz32", native_math_clz32},
    {"imul", native_math_imul},
    {"fround", native_math_fround},
    {"acos", native_math_acos}, {"acosh", native_math_acosh},
    {"asin", native_math_asin}, {"asinh", native_math_asinh},
    {"atan", native_math_atan}, {"atanh", native_math_atanh},
    {"cos", native_math_cos},   {"cosh", native_math_cosh},
    {"exp", native_math_exp},   {"expm1", native_math_expm1},
    {"log10", native_math_log10}, {"log1p", native_math_log1p},
    {"log2", native_math_log2},
    {"sin", native_math_sin},   {"sinh", native_math_sinh},
    {"tan", native_math_tan},   {"tanh", native_math_tanh},
    {"sumPrecise", m_math_sum_precise},
};

/* BYTES_PER_ELEMENT rides the ctor fns and the per-kind proto
 * objects (the boot plants both) */
static const HostConst kTaBytes1[] = {{"BYTES_PER_ELEMENT", 1.0}};
static const HostConst kTaBytes2[] = {{"BYTES_PER_ELEMENT", 2.0}};
static const HostConst kTaBytes4[] = {{"BYTES_PER_ELEMENT", 4.0}};
static const HostConst kTaBytes8[] = {{"BYTES_PER_ELEMENT", 8.0}};

static const HostConst kNumberConsts[] = {
    {"POSITIVE_INFINITY", INFINITY},
    {"NEGATIVE_INFINITY", -INFINITY},
    {"NaN", NAN},
    /* spec's exact numeric-constant faces (Sputnik in-operator family
     * reaches for MAX_VALUE/MIN_VALUE/MAX_SAFE_INTEGER/MIN_SAFE_
     * integer/EPSILON); doubles carry them exactly */
    {"MAX_VALUE", 1.7976931348623157e308},
    {"MIN_VALUE", 5e-324},
    {"MAX_SAFE_INTEGER", 9007199254740991.0},
    {"MIN_SAFE_INTEGER", -9007199254740991.0},
    {"EPSILON", 2.220446049250313e-16},
};
static const HostConst kESConsts[] = {
    {"CONNECTING", 0},
    {"OPEN", 1},
    {"CLOSED", 2},
};

static const HostConst kNanConsts[] = {
    {"NaN", NAN},
};
static const HostConst kInfinityConsts[] = {
    {"Infinity", INFINITY},
};
static const HostConst kMathConsts[] = {
    {"PI", 3.141592653589793},
    {"E", 2.718281828459045},
    {"LN2", 0.6931471805599453},
    {"LN10", 2.302585092994046},
    {"LOG2E", 1.4426950408889634},
    {"LOG10E", 0.4342944819032518},
    {"SQRT1_2", 0.7071067811865476},
    {"SQRT2", 1.4142135623730951},
};

/* — parseInt / parseFloat — */

/* StrWhiteSpaceChar (spec): the ASCII ws plus U+00A0, U+1680,
 * U+2000..U+200A, U+2028, U+2029, U+202F, U+205F, U+3000 and U+FEFF —
 * matched here as UTF-8 byte sequences (the byte-world parse boundary).
 * Spec also counts any Unicode Zs (all of which are enumerated in this
 * list since Unicode 4), so this is the exact set */
static int parse_ws(const char* p, size_t len, size_t* i) {
    while (*i < len) {
        unsigned char c = (unsigned char)p[*i];
        if (c == ' ' || (c >= 0x09 && c <= 0x0D)) { (*i)++; continue; }
        if (c == 0xC2 && *i + 1 < len &&
            (unsigned char)p[*i + 1] == 0xA0) { (*i) += 2; continue; }
        if (c == 0xE1 && *i + 2 < len &&
            (unsigned char)p[*i + 1] == 0x9A &&
            (unsigned char)p[*i + 2] == 0x80) { (*i) += 3; continue; }
        if (c == 0xE2 && *i + 2 < len) {
            unsigned char c1 = (unsigned char)p[*i + 1];
            unsigned char c2 = (unsigned char)p[*i + 2];
            if (c1 == 0x80 && c2 >= 0x80 && c2 <= 0x8A) { (*i) += 3; continue; }
            if (c1 == 0x80 && (c2 == 0xA8 || c2 == 0xA9 || c2 == 0xAF)) { (*i) += 3; continue; }
            if (c1 == 0x81 && c2 == 0x9F) { (*i) += 3; continue; }
        }
        if (c == 0xE3 && *i + 2 < len &&
            (unsigned char)p[*i + 1] == 0x80 &&
            (unsigned char)p[*i + 2] == 0x80) { (*i) += 3; continue; }
        if (c == 0xEF && *i + 2 < len &&
            (unsigned char)p[*i + 1] == 0xBB &&
            (unsigned char)p[*i + 2] == 0xBF) { (*i) += 3; continue; }
        return 0;
    }
    return 1;
}

static int hex_digit_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'G' && c <= 'Z') return c - 'G' + 16;
    if (c >= 'g' && c <= 'z') return c - 'g' + 16;
    return -1;
}

static MValue native_parseInt(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    /* spec: ToString(input) — the throwing protocol (objects walk their
     * toString/valueOf, Symbol throws) */
    MString* s = argc >= 1
                     ? m_as_string(m_vm_to_string(vm, args[0]))
                     : m_string_new("", 0);
    char* scratch = m_str_utf8dup(s); /* the byte-world parse boundary */
    const char* p = scratch;
    size_t i = 0, len = strlen(scratch);
    parse_ws(p, len, &i);
    int sign = 1;
    if (i < len && (p[i] == '+' || p[i] == '-')) {
        if (p[i] == '-') sign = -1;
        i++;
    }
    int radix = 0; /* infer */
    if (argc >= 2 && args[1] != M_UNDEFINED) {
        /* spec: radix = ToInt32(radix); 0 means "default" (NaN and
         * ±Infinity all fold to +0 there), otherwise the range is
         * [2, 36] or the result is NaN. fmod(±Infinity, 2^32) is NaN —
         * the non-finite case must be folded to 0 *before* the fmod,
         * or the NaN slips past the u != 0 gate and the (int) cast at
         * the bottom sees it (undefined in C: 0 on ARM, INT_MIN on
         * x86-64 — parseInt("11", Infinity) went NaN on x86 CI) */
        double r = trunc(m_to_number_value(vm, args[1]));
        double u = isfinite(r) ? fmod(r, 4294967296.0) : 0.0;
        if (u < 0) u += 4294967296.0; /* ToUint32 with the sign wrap */
        if (u != 0.0) {
            if (u < 2 || u > 36) { free(scratch); return m_number_value(NAN); }
            radix = (int)u;
        }
    }
    if ((radix == 0 || radix == 16) && i + 1 < len && p[i] == '0' && (p[i+1] == 'x' || p[i+1] == 'X')) {
        radix = 16;
        i += 2;
    }
    if (radix == 0) radix = 10;
    double acc = 0.0;
    uint32_t ndig = 0;
    for (;;) {
        if (i >= len) break;
        int d = hex_digit_val(p[i]);
        if (d < 0 || d >= radix) break;
        acc = acc * (double)radix + (double)d;
        i++;
        ndig++;
    }
    if (ndig == 0) { free(scratch); return m_number_value(NAN); }
    free(scratch);
    return m_number_value((double)sign * acc);
}

static MValue native_parseFloat(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    /* spec: ToString(input) — the throwing protocol (objects walk their
     * toString/valueOf, Symbol throws) */
    MString* s = argc >= 1
                     ? m_as_string(m_vm_to_string(vm, args[0]))
                     : m_string_new("", 0);
    char* scratch = m_str_utf8dup(s); /* the byte-world parse boundary */
    const char* p = scratch;
    size_t i = 0, len = strlen(scratch);
    parse_ws(p, len, &i);
    int sign = 1;
    if (i < len && (p[i] == '+' || p[i] == '-')) {
        if (p[i] == '-') sign = -1;
        i++;
    }
    /* the Infinity literal is case-sensitive: "infinity"/"INFINITY" are
     * NaN, "Infinity" is Infinity (strtod would accept both) */
    if (len - i >= 8 && memcmp(p + i, "Infinity", 8) == 0) {
        free(scratch);
        return m_number_value((double)sign * INFINITY);
    }
    if (len - i >= 3) {
        char a = p[i], b = p[i + 1], c = p[i + 2];
        a |= 32; b |= 32; c |= 32; /* ASCII lowercase fold */
        if (a == 'i' && b == 'n' && c == 'f') { /* any case but exact */
            free(scratch);
            return m_number_value(NAN);
        }
    }
    /* JS parseFloat does not do hex floats: "0x10" -> 0 (stops at 'x') */
    if (i + 1 < len && p[i] == '0' && (p[i + 1] == 'x' || p[i + 1] == 'X')) {
        free(scratch);
        return m_number_value(0.0 * (double)sign);
    }
    char* buf = malloc(len - i + 1);
    if (!buf) m_fatal("out of memory");
    memcpy(buf, p + i, len - i);
    buf[len - i] = '\0';
    char* end = NULL;
    errno = 0;
    double d = strtod(buf, &end);
    if (end == buf) { free(buf); free(scratch); return m_number_value(NAN); }
    free(buf);
    free(scratch);
    return m_number_value((double)sign * d);
}

static const MNativeEntry kParseIntNatives[] = {
    {"parseInt", native_parseInt},
};
static const MNativeEntry kParseFloatNatives[] = {
    {"parseFloat", native_parseFloat},
};

/* — JSON — */

#define JSON_NEST_MAX 4096
typedef struct {
    char* buf;
    size_t len, cap;
    int heap; /* 0: the buffer is caller stack — grow means move, not realloc */
    VM* vm; /* back-pointer: circular refs must throw */
    MValue replacerFn;   /* the callable replacer (args[1]) or M_UNDEFINED */
    MValue propertyList; /* array-replacer: MArray of unique string keys, else M_UNDEFINED */
} JsonOut;

static void jout_need(JsonOut* j, size_t n) {
    if (j->len + n + 1 > j->cap) {
        size_t ncap = j->cap ? j->cap : 8;
        while (j->len + n + 1 > ncap) ncap *= 2;
        if (j->heap) {
            j->buf = realloc(j->buf, ncap);
        } else { /* move off the stack scratch once, then heap-realloc */
            char* grown = malloc(ncap);
            if (!grown) m_fatal("out of memory");
            memcpy(grown, j->buf, j->len);
            j->buf = grown;
            j->heap = 1;
        }
        j->cap = ncap;
        if (!j->buf) m_fatal("out of memory");
    }
}
static void jout_lit(JsonOut* j, const char* s) {
    size_t n = strlen(s);
    jout_need(j, n);
    memcpy(j->buf + j->len, s, n);
    j->len += n;
}
static void jout_raw(JsonOut* j, const char* s, size_t n) {
    jout_need(j, n);
    memcpy(j->buf + j->len, s, n);
    j->len += n;
}

/* JSONStringify of a string: quotes plus the spec's escape set */
static void jout_rawstr(JsonOut* j, MString* s) {
    for (uint32_t i = 0; i < s->len; i++) {
        uint32_t u = s->units[i];
        if (u >= 0xD800 && u <= 0xDBFF && i + 1 < s->len &&
            s->units[i + 1] >= 0xDC00 && s->units[i + 1] <= 0xDFFF) {
            uint32_t cp = 0x10000 + (((u - 0xD800) << 10) |
                                     (s->units[i + 1] - 0xDC00));
            char enc[4];
            int n = 0;
            if (cp < 0x80) { enc[n++] = (char)cp; }
            else if (cp < 0x800) {
                enc[n++] = (char)(0xC0 | (cp >> 6));
                enc[n++] = (char)(0x80 | (cp & 0x3F));
            } else if (cp < 0x10000) {
                enc[n++] = (char)(0xE0 | (cp >> 12));
                enc[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                enc[n++] = (char)(0x80 | (cp & 0x3F));
            } else {
                enc[n++] = (char)(0xF0 | (cp >> 18));
                enc[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                enc[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                enc[n++] = (char)(0x80 | (cp & 0x3F));
            }
            jout_raw(j, enc, (size_t)n);
            i++;
            continue;
        }
        if (u >= 0xD800 && u <= 0xDFFF) {
            /* lone surrogate: the string path's law — lowercase \uXXXX */
            char tmp[7];
            snprintf(tmp, sizeof tmp, "\\u%04x", u);
            jout_lit(j, tmp);
            continue;
        }
        if (u < 0x80) {
            char c = (char)u;
            jout_raw(j, &c, 1);
            continue;
        }
        char enc[3];
        int n = 0;
        if (u < 0x800) {
            enc[n++] = (char)(0xC0 | (u >> 6));
            enc[n++] = (char)(0x80 | (u & 0x3F));
        } else {
            enc[n++] = (char)(0xE0 | (u >> 12));
            enc[n++] = (char)(0x80 | ((u >> 6) & 0x3F));
            enc[n++] = (char)(0x80 | (u & 0x3F));
        }
        jout_raw(j, enc, (size_t)n);
    }
}

static void jout_string(JsonOut* j, MString* s) {
    /* the common case is a plain-ASCII run with nothing to escape:
     * check once, emit once — a per-code-unit capacity check is the
     * hot path this avoids */
    int plain = 1;
    for (uint32_t i = 0; i < s->len && plain; i++) {
        uint32_t u = s->units[i];
        if (u < 0x20 || u >= 0x7f || u == '"' || u == '\\') plain = 0;
    }
    if (plain) {
        jout_need(j, s->len + 2);
        char* p = j->buf + j->len;
        *p++ = '"';
        for (uint32_t i = 0; i < s->len; i++) p[i] = (char)s->units[i];
        p[s->len] = '"';
        j->len += s->len + 2;
        return;
    }
    /* JSON.stringify over code units (spec + V8 parity): control and
     * quote/backslash escape; a well-formed unit sequence (BMP scalar or
     * a complete surrogate pair) emits raw UTF-8; a lone surrogate emits
     * its lowercase \\uXXXX form — Node truth, probe-verified. */
    jout_lit(j, "\"");
    for (uint32_t i = 0; i < s->len; i++) {
        uint32_t u = s->units[i];
        if (u == '"') { jout_lit(j, "\\\""); continue; }
        if (u == '\\') { jout_lit(j, "\\\\"); continue; }
        if (u == '\n') { jout_lit(j, "\\n"); continue; }
        if (u == '\r') { jout_lit(j, "\\r"); continue; }
        if (u == '\t') { jout_lit(j, "\\t"); continue; }
        if (u == 0x08) { jout_lit(j, "\\b"); continue; }
        if (u == 0x0c) { jout_lit(j, "\\f"); continue; }
        if (u < 0x20) {
            char tmp[8];
            snprintf(tmp, sizeof tmp, "\\u%04x", u);
            jout_lit(j, tmp);
            continue;
        }
        uint32_t cp = 0xFFFFFFFFu;
        if (u < 0x80) {
            cp = u;
        } else if (u < 0x800) {
            cp = u;
        } else if (u >= 0xD800 && u <= 0xDBFF && i + 1 < s->len &&
                   s->units[i + 1] >= 0xDC00 && s->units[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((u - 0xD800) << 10) + (s->units[i + 1] - 0xDC00);
            i++;
        } else if (u >= 0xD800 && u <= 0xDFFF) {
            char tmp[8];
            snprintf(tmp, sizeof tmp, "\\u%04x", u);
            jout_lit(j, tmp);
            continue;
        } else {
            cp = u;
        }
        char enc[4];
        int n = 0;
        if (cp < 0x80) {
            enc[n++] = (char)cp;
        } else if (cp < 0x800) {
            enc[n++] = (char)(0xC0 | (cp >> 6));
            enc[n++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            enc[n++] = (char)(0xE0 | (cp >> 12));
            enc[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            enc[n++] = (char)(0x80 | (cp & 0x3F));
        } else {
            enc[n++] = (char)(0xF0 | (cp >> 18));
            enc[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            enc[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            enc[n++] = (char)(0x80 | (cp & 0x3F));
        }
        jout_raw(j, enc, (size_t)n);
    }
    jout_lit(j, "\"");
}

static void jout_indent(JsonOut* j, uint32_t depth, MString* unit) {
    /* indent units: JSON.stringify's space argument — ASCII by
     * contract (V8 truncates the unit run to 10; any unit is legal;
     * non-ASCII units encode UTF-8 raw like any other emit) */
    jout_raw(j, "\n", 1);
    uint32_t n = 0;
    char* u8 = m_string_utf8(unit, &n);
    for (uint32_t i = 0; i < depth; i++) jout_raw(j, u8, n);
    free(u8);
}

static void stringify_value(JsonOut* j, MValue v, uint32_t depth, MValue key,
                            MValue holder, MString* unit, void* seen[],
                            uint32_t* nseen);
/* emit one object member (separator + indent + quoted key + value);
 * 0 when the member serialized to the undefined marker — the member
 * is dropped, spec SerializeJSONObject */
static int emit_member(JsonOut* j, MValue holder, MValue member, MValue key,
                       uint32_t depth, MString* unit, void* seen[],
                       uint32_t* nseen, int* first);

/* serialize one member into a scratch buffer; returns 0 when it seria-
 * lized to the undefined marker (objects drop such members, arrays
 * render them as null — per spec) */
static int is_raw_json(MValue v); /* the rawJSON passthrough */
static int stringify_member(JsonOut* j, MValue v, uint32_t depth, MValue key,
                            MValue holder, MString* unit, void* seen[],
                            uint32_t* nseen) {
    /* the undefined test needs a serialized copy, but members are short:
     * a stack scratch avoids a malloc/free pair per member per object;
     * jout_need moves to the heap if a member ever outgrows 256 bytes */
    char scratch[256];
    JsonOut t = {0};
    t.vm = j->vm;
    t.buf = scratch;
    t.cap = sizeof scratch;
    t.heap = 0;
    t.replacerFn = j->replacerFn;
    t.propertyList = j->propertyList;
    stringify_value(&t, v, depth, key, holder, unit, seen, nseen);
    if (t.len == 1 && t.buf[0] == '\x01') {
        if (t.heap) free(t.buf);
        return 0;
    }
    jout_raw(j, t.buf, t.len);
    if (t.heap) free(t.buf);
    return 1;
}

static void sep_if(JsonOut* j, int* first, MString* unit, uint32_t depth) {
    if (*first) {
        *first = 0;
    } else {
        jout_lit(j, ",");
        (void)unit;
        (void)depth;
    }
}

/* the spec's wrapper unwrap for SerializeJSONProperty step 4 — String →
 * ToString (hint-String OrdinaryToPrimitive; the user toString override
 * fires), Number → ToNumber (hint-Number; the user valueOf override
 * fires, toString never consulted), Boolean → the raw [[BooleanData]]
 * slot (overrides ignored), Symbol → the excluded sentinel. Non-wrappers
 * pass through unchanged. Exceptions from the override calls throw
 * raw, node-true. */
static MValue j_unwrap_wrapper(VM* vm, MValue v, int* isSymbol) {
    if (!m_is_obj(v)) return v;
    MValue slot = m_wrapper_prim(v);
    if (slot == v) return v; /* not a wrapper */
    if (m_is_string(slot)) return m_vm_to_string(vm, v);
    if (m_is_number(slot)) return m_number_value(m_to_number_value(vm, v));
    if (slot == M_TRUE || slot == M_FALSE) return slot;
    if (m_is_sym(slot)) { *isSymbol = 1; return M_UNDEFINED; }
    return v; /* unknown wrapper kind: pass through */
}

/* follow-through — the shared named-layer member walk for
 * the views/carriers JSON law and the promise-face serializer:
 * own enumerable string keys, snapshot once (spec's
 * EnumerableOwnPropertyNames at SerializeJSONObject step 6 — a
 * member's getter deleting a later key still sees it serialize as
 * Get → undefined → replacer-or-drop), Get per key at emission time.
 * When the caller carries an array PropertyList, the list is the key
 * order (spec MakePropertyList): Get per listed key, no enumeration.
 * `named` may be null (propertyList path only). Returns 1 always. */
static int emit_named_members(JsonOut* j, MValue v, MObject* named,
                              int* first, MString* unit, void* seen[],
                              uint32_t* nseen, uint32_t depth) {
    if (m_is_arr(j->propertyList)) {
        MArray* pl = m_as_arr(j->propertyList);
        for (uint32_t i = 0; i < pl->len; i++) {
            MValue key = pl->items[i]; /* strings by construction */
            MValue member = m_vm_get_prop_key(j->vm, v, key);
            emit_member(j, v, member, key, depth, unit, seen, nseen,
                        first);
        }
        return 1;
    }
    if (!named) return 1;
    MArray* keys = m_array_new();
    MEnumCursor ec = {0};
    MEnumItem it;
    while (m_enum_next(named, &ec, &it)) {
        if (!m_is_string(it.key)) continue;
        { MString* hk = (MString*)m_as_ptr(it.key);
          if (hk->len > 0 && hk->units[0] == 0x01) continue; }
        if (!m_prop_enumerable(named, it.key)) continue;
        m_array_set(keys, keys->len, it.key);
    }
    for (uint32_t i = 0; i < keys->len; i++) {
        MValue mkey = keys->items[i];
        MValue member = m_vm_get_prop_key(j->vm, v, mkey);
        emit_member(j, v, member, mkey, depth, unit, seen, nseen, first);
    }
    return 1;
}
/* the circular-identity book for one value — 1 enters, 0 throws */
static int json_seen(JsonOut* j, void* id, void* seen[], uint32_t* nseen) {
    (void)j;
    for (uint32_t i = 0; i < *nseen; i++)
        if (seen[i] == id) return 0;
    if (*nseen < 64) seen[(*nseen)++] = id;
    return 1;
}
static void stringify_value(JsonOut* j, MValue v, uint32_t depth, MValue key,
                            MValue holder, MString* unit, void* seen[],
                            uint32_t* nseen) {
    /* native recursion budget: deep structures would otherwise
     * exhaust the C stack (mikro: RangeError, node-true for
     * pathological depths) */
    if (depth > JSON_NEST_MAX)
        m_throw_named(j->vm, "RangeError",
                      "Maximum call stack size exceeded");
    /* the toJSON consult (spec: SerializeJSONProperty consults a callable
     * toJSON on every serialized value, member key as argument, value as
     * `this`; toJSON's exceptions propagate). A replaced value simply
     * re-enters the dispatch below — the consult runs at most once per
     * value occurrence, per spec. Primitive kinds skip the consult. */
    if (m_is_obj(v) || m_is_arr(v) || m_is_set(v) || m_is_map(v) ||
        m_is_promise(v) || m_is_fn(v) ||
        m_is_typedarray(v) || m_is_dataview(v) || m_is_arraybuffer(v) ||
        m_is_buffer(v)) {
        MValue jres;
        if (m_to_json_consult(j->vm, v, key, &jres)) v = jres;
    }
    /* the fn-replacer consult (spec step 3, after toJSON): the caller
     * pair (holder = the parent, key) — replacer.call(holder, key, v);
     * exceptions propagate raw, node-true */
    if (j->replacerFn != M_UNDEFINED) {
        MValue argv[2] = { key, v };
        v = m_call_value(j->vm, j->replacerFn, holder, argv, 2);
    }
    /* the rawJSON passthrough (spec SerializeJSONProperty step 4 —
     * after toJSON + replacer): an [[IsRawJSON]] object emits its
     * rawJSON own property verbatim */
    if (is_raw_json(v)) {
        MString* raw = m_as_string(m_object_get(
            m_as_obj(v), m_ptr_value(m_string_new("rawJSON", 7))));
        jout_rawstr(j, raw);
        return;
    }
    /* wrapper objects serialize as their [[PrimitiveValue]] —
     * via ToString/ToNumber with user overrides firing (spec
     * SerializeJSONProperty step 4), not the raw slot */
    if (m_is_obj(v)) {
        int symw = 0;
        MValue prim = j_unwrap_wrapper(j->vm, v, &symw);
        if (symw) { jout_lit(j, "\x01"); return; }
        if (prim != v) {
            stringify_value(j, prim, depth, key, holder, unit, seen, nseen);
            return;
        }
    }
    if (m_is_string(v)) {
        jout_string(j, m_as_string(v));
        return;
    }
    if (m_is_number(v)) {
        double d = m_as_double(v);
        if (isnan(d) || isinf(d)) {
            jout_lit(j, "null"); /* JSON has no NaN/Infinity */
            return;
        }
        char nb[48];
        int nn = m_number_ascii(nb, sizeof nb, d);
        jout_raw(j, nb, (size_t)nn); /* one path with m_number_string */
        return;
    }
    if (v == M_TRUE) { jout_lit(j, "true"); return; }
    if (v == M_FALSE) { jout_lit(j, "false"); return; }
    if (v == M_NULL) { jout_lit(j, "null"); return; }
    if (v == M_UNDEFINED || m_is_fn(v)) {
        jout_lit(j, "\x01"); /* the member helper erases this */
        return;
    }
    if (m_is_arr(v)) {
        MArray* a = m_as_arr(v);
        for (uint32_t i = 0; i < *nseen; i++)
            if (seen[i] == (void*)a)
                m_throw_named(j->vm, "TypeError",
                      "Converting circular structure to JSON");
        if (*nseen < 64) seen[(*nseen)++] = a;
        jout_lit(j, "[");
        int first = 1;
        for (uint32_t i = 0; i < a->len; i++) {
            sep_if(j, &first, unit, depth);
            if (unit->len) jout_indent(j, depth + 1, unit);
            char ib[12];
            int in = snprintf(ib, sizeof ib, "%u", i);
            MValue ikey = m_ptr_value(m_string_new(ib, (uint32_t)in));
            MValue elt = a->items[i] == M_HOLE ? M_UNDEFINED : a->items[i];
            if (!stringify_member(j, elt, depth + 1, ikey, v, unit, seen, nseen))
                jout_lit(j, "null");
        }
        if (unit->len && a->len) jout_indent(j, depth, unit);
        jout_lit(j, "]");
        if (*nseen) (*nseen)--;
        return;
    }
    if (m_is_set(v) || m_is_map(v)) {
        jout_lit(j, "{}"); /* spec: JSON.stringify(new Set/Map()) === "{}" */
        return;
    }
    if (m_is_promise(v)) {
        /* the carrier named layer on promise faces + the
         * views/carriers law (follow-through): the own
         * enumerable string keys serialize exactly like an ordinary
         * object's; with no store and no propertyList it stays {} —
         * probe-verified vs Node */
        MPromise* p = m_as_promise(v);
        MObject* o = p->named;
        if (!json_seen(j, (void*)v, seen, nseen))
            m_throw_named(j->vm, "TypeError",
                          "Converting circular structure to JSON");
        jout_lit(j, "{");
        int first = 1;
        if (o || m_is_arr(j->propertyList))
            emit_named_members(j, v, o, &first, unit, seen, nseen, depth);
        if (unit->len && !first) jout_indent(j, depth, unit);
        jout_lit(j, "}");
        if (*nseen) (*nseen)--;
        return;
    }
    if (m_is_typedarray(v)) {
        /* node (probe-verified): a typed array serializes as an object
         * with ascending enumerable index keys — {"0":97,"1":98} —
         * then its own enumerable named keys (the views/carriers law,
         * follow-through). The length prop is not enumerable
         * and never appears. Element values are always numbers;
         * NaN/Infinity print null per the JSON law. With an array
         * PropertyList, the list is the key order (spec MakePropertyList) —
         * named and indices alike ride the list's Get-per-key path. */
        MTypedArray* t = m_as_typedarray(v);
        if (!json_seen(j, (void*)v, seen, nseen))
            m_throw_named(j->vm, "TypeError",
                          "Converting circular structure to JSON");
        jout_lit(j, "{");
        int first = 1;
        if (m_is_arr(j->propertyList)) {
            emit_named_members(j, v, t->named, &first, unit, seen, nseen,
                               depth);
        } else {
            for (uint32_t i = 0; i < t->length; i++) {
                sep_if(j, &first, unit, depth);
                if (unit->len) jout_indent(j, depth + 1, unit);
                char kb[12];
                int nn = snprintf(kb, sizeof kb, "\"%u\":", i);
                jout_raw(j, kb, (size_t)nn);
                if (unit->len) jout_lit(j, " ");
                char ib[12];
                int in = snprintf(ib, sizeof ib, "%u", i);
                MValue ikey = m_ptr_value(m_string_new(ib, (uint32_t)in));
                stringify_value(j, m_number_value(m_ta_get(t, i)),
                                depth + 1, ikey, v, unit, seen, nseen);
            }
            if (t->named)
                emit_named_members(j, v, t->named, &first, unit, seen,
                                   nseen, depth);
        }
        if (unit->len && !first) jout_indent(j, depth, unit);
        jout_lit(j, "}");
        if (*nseen) (*nseen)--;
        return;
    }
    if (m_is_arraybuffer(v) || m_is_dataview(v)) {
        /* the views/carriers law (follow-through): the own
         * enumerable string keys serialize like an ordinary object's
         * (no integer lane exists on these faces); with no store and
         * no propertyList it stays {} — probe-verified vs Node */
        MObject* named = m_is_arraybuffer(v)
            ? m_as_arraybuffer(v)->named
            : m_as_dataview(v)->named;
        if (!json_seen(j, (void*)v, seen, nseen))
            m_throw_named(j->vm, "TypeError",
                          "Converting circular structure to JSON");
        jout_lit(j, "{");
        int first = 1;
        if (named || m_is_arr(j->propertyList))
            emit_named_members(j, v, named, &first, unit, seen, nseen,
                               depth);
        if (unit->len && !first) jout_indent(j, depth, unit);
        jout_lit(j, "}");
        if (*nseen) (*nseen)--;
        return;
    }
    if (m_is_buffer(v)) {
        /* node's Buffer.toJSON —
         * {"type":"Buffer","data":[bytes]} verbatim */
        MString* d = m_as_buffer(v)->data;
        jout_lit(j, "{\"type\":\"Buffer\",\"data\":[");
        int first = 1;
        for (uint32_t i = 0; i < d->len; i++) {
            if (!first) jout_lit(j, ",");
            char nb[8];
            int n = snprintf(nb, sizeof nb, "%u", (unsigned char)d->units[i]);
            jout_raw(j, nb, (size_t)n);
            first = 0;
        }
        jout_lit(j, "]}");
        return;
    }
    if (m_is_sym(v)) {
        /* symbols drop as members and yield undefined at top level,
         * exactly like functions (probe-verified vs Node) */
        jout_lit(j, "\x01");
        return;
    }
    if (m_is_obj(v)) {
        MObject* o = m_as_obj(v);
        for (uint32_t i = 0; i < *nseen; i++)
            if (seen[i] == (void*)o)
                m_throw_named(j->vm, "TypeError",
                      "Converting circular structure to JSON");
        if (*nseen < 64) seen[(*nseen)++] = o;
        jout_lit(j, "{");
        int first = 1;
        if (m_is_arr(j->propertyList)) {
            /* the array-replacer path (spec SerializeJSONObject with a
             * PropertyList): the list is the key order, duplicates and
             * non-string/number members already scrubbed; Get(O, key)
             * fires accessors and throws propagate raw; list keys
             * missing from the object serialize nothing (Get →
             * undefined → dropped) */
            MArray* pl = m_as_arr(j->propertyList);
            for (uint32_t i = 0; i < pl->len; i++) {
                MValue key = pl->items[i]; /* strings by construction */
                MValue member = m_vm_get_prop_key(j->vm, v, key);
                emit_member(j, v, member, key, depth, unit, seen, nseen,
                            &first);
            }
        } else {
            /* snapshot the own enumerable string keys once (spec
             * EnumerableOwnPropertyNames at step 6 of SerializeJSONObject)
             * — member values are Get re-resolved at serialization time,
             * so a member's getter deleting a later member still sees it
             * serialize as Get → undefined → replacer-or-drop, per spec */
            MArray* keys = m_array_new();
            MEnumCursor ec = {0};
            MEnumItem it;
            while (m_enum_next(o, &ec, &it)) {
                if (!m_is_string(it.key)) continue;
                { MString* hk = (MString*)m_as_ptr(it.key);
                  if (hk->len > 0 && hk->units[0] == 0x01) continue; }
                if (!m_prop_enumerable(o, it.key)) continue;
                m_array_set(keys, keys->len, it.key);
            }
            for (uint32_t i = 0; i < keys->len; i++) {
                MValue mkey = keys->items[i];
                MValue member = m_vm_get_prop_key(j->vm, v, mkey);
                emit_member(j, v, member, mkey, depth, unit, seen, nseen,
                            &first);
            }
        }
        if (unit->len && !first) jout_indent(j, depth, unit);
        jout_lit(j, "}");
        if (*nseen) (*nseen)--;
        return;
    }
    jout_lit(j, "null");
}

static int emit_member(JsonOut* j, MValue holder, MValue member, MValue key,
                       uint32_t depth, MString* unit, void* seen[],
                       uint32_t* nseen, int* first) {
    char scratch[256];
    JsonOut t = {0};
    t.vm = j->vm;
    t.buf = scratch;
    t.cap = sizeof scratch;
    t.heap = 0;
    t.replacerFn = j->replacerFn;
    t.propertyList = j->propertyList;
    stringify_value(&t, member, depth + 1, key, holder, unit, seen, nseen);
    if (t.len == 1 && t.buf[0] == '\x01') {
        if (t.heap) free(t.buf);
        return 0;
    }
    sep_if(j, first, unit, depth);
    if (unit->len) jout_indent(j, depth + 1, unit);
    jout_string(j, m_as_string(key));
    jout_lit(j, unit->len ? ": " : ":");
    jout_raw(j, t.buf, t.len);
    if (t.heap) free(t.buf);
    return 1;
}

/* the array-replacer PropertyList (spec MakePropertyList): String and
 * Number elements ToString'd (numbers via the number-to-string law),
 * anything else ignored, duplicates dropped first-occurrence-first */
static MValue j_property_list(VM* vm, MArray* a) {
    MArray* out = m_array_new();
    for (uint32_t i = 0; i < a->len; i++) {
        MValue e = a->items[i];
        if (m_is_hole(e) || e == M_UNDEFINED) continue;
        MValue key = M_UNDEFINED;
        if (m_is_string(e)) {
            key = m_ptr_value(m_as_string(e));
        } else if (m_is_number(e)) {
            double d = m_as_double(e);
            char nb[48];
            int n = m_number_ascii(nb, sizeof nb, d); /* NaN/Infinity: the spec ToString law */
            key = m_ptr_value(m_string_new(nb, (uint32_t)n));
        } else if (m_is_obj(e)) {
            /* [[StringData]]/[[NumberData]] carriers: ToString(item) —
             * the user toString override fires, valueOf never called */
            MValue slot = m_wrapper_prim(e);
            if (m_is_string(slot) || m_is_number(slot)) {
                MValue pv = m_vm_to_string(vm, e);
                key = m_ptr_value(m_as_string(pv));
            } else {
                continue;
            }
        } else {
            continue;
        }
        int dup = 0;
        for (uint32_t k = 0; k < out->len; k++) {
            MString* p = m_as_string(out->items[k]);
            MString* q = m_as_string(key);
            if (p->len == q->len && memcmp(p->units, q->units, p->len * 2) == 0) {
                dup = 1;
                break;
            }
        }
        if (!dup) m_array_set(out, out->len, key);
    }
    (void)vm;
    return m_arr_value(out);
}

static MValue native_json_stringify(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0) return M_UNDEFINED;
    MValue replacerFn = M_UNDEFINED;
    MValue propertyList = M_UNDEFINED;
    if (argc > 1 && args[1] != M_UNDEFINED && args[1] != M_NULL) {
        if (m_is_fn(args[1])) {
            replacerFn = args[1];
        } else if (m_is_arr(args[1])) {
            /* spec: a non-callable object replacer that is an array →
             * PropertyList; any other object (42, "s", true) → ignored */
            propertyList = j_property_list(vm, m_as_arr(args[1]));
        }
    }

    MString* unit = m_string_new("", 0);
    if (argc > 2) {
        MValue sp = args[2];
        if (m_is_obj(sp)) {
            /* spec ToString(space): user toString overrides fire;
             * wrappers unwrap via ToString/ToNumber with overrides —
             * Number(2) spaces, String("xx") gaps with xx; exceptions
             * propagate raw */
            MValue slot = m_wrapper_prim(sp);
            if (m_is_string(slot)) {
                sp = m_vm_to_string(vm, sp);
            } else if (m_is_number(slot)) {
                sp = m_number_value(m_to_number_value(vm, sp));
            } else {
                sp = slot; /* boolean/symbol: the slot (overrides ignored) */
            }
        }
        if (m_is_number(sp)) {
            double d = m_to_number_value(vm, sp);
            if (d >= 1) {
                int n = d > 10 ? 10 : (int)d;
                unit = m_string_new("          ", (uint32_t)n);
            }
        } else if (m_is_string(sp)) {
            MString* s = m_as_string(sp);
            uint32_t n = s->len > 10 ? 10 : s->len;
            if (n) unit = m_string_units(s->units, n);
        }
    }

    JsonOut j = {0};
    j.vm = vm;
    j.cap = 64;
    j.heap = 1;
    j.buf = malloc(j.cap);
    if (!j.buf) m_fatal("out of memory");
    j.replacerFn = replacerFn;
    j.propertyList = propertyList;
    /* the spec's root holder: {"": value} — the replacer's receiver at
     * the root call, and the Get source for key "" */
    MObject* holderO = m_object_new();
    holderO->proto = m_object_proto_object();
    m_object_set(holderO, m_ptr_value(m_string_new("", 0)), args[0]);
    MValue topHolder = m_obj_value(holderO);
    void* seen[64];
    uint32_t nseen = 0;
    MValue topKey = m_ptr_value(m_string_new("", 0));
    if (!stringify_member(&j, args[0], 0, topKey, topHolder, unit, seen, &nseen)) {
        free(j.buf);
        return M_UNDEFINED; /* top-level undefined/function: undefined */
    }
    MString* out = m_string_new(j.buf, (uint32_t)j.len);
    free(j.buf); /* m_string_new copies the bytes; the scratch is ours to free */
    return m_ptr_value(out);
}

/* — JSON source-text records : JSON.parse's reviver now
 * receives (key, value, context); context.source carries the exact
 * source text of the literal node that produced the value (leaves
 * only — objects/arrays have no source). The arena is a flat recs
 * list; container records are minted at the opening brace/bracket
 * and backpatched at the close; each rec owns its child-index list
 * (arrays) or key/child entry list (objects). Freed wholesale after
 * the walk. Built only when a reviver is present — the no-reviver
 * fast path pays nothing. */
typedef struct { MValue key; uint32_t child; } JEntry;

typedef struct {
    uint8_t isLeaf;       /* 1: not object/array */
    size_t start, end;    /* source span in the UTF-8 parse buffer */
    JEntry* entries;      /* objects: own member list (last-wins dups) */
    uint32_t entryN, entryCap;
    uint32_t* children;   /* arrays: own child rec indices, in order */
    uint32_t childN, childCap;
    MValue value;         /* the parsed value — the walk's SameValue gate */
} JRec;

typedef struct {
    JRec* recs; size_t n, cap;
    const char* src; size_t srcLen; /* the UTF-8 parse buffer */
} JArena;

#define J_REC_NONE 0xFFFFFFFFu

static uint32_t jrec_push(JArena* a, uint8_t isLeaf, size_t start,
                          size_t end, MValue value) {
    if (a->n == a->cap) {
        a->cap = a->cap ? a->cap * 2 : 16;
        a->recs = realloc(a->recs, a->cap * sizeof(JRec));
        if (!a->recs) m_fatal("out of memory");
    }
    uint32_t idx = (uint32_t)a->n++;
    memset(&a->recs[idx], 0, sizeof(JRec));
    a->recs[idx].isLeaf = isLeaf;
    a->recs[idx].start = start;
    a->recs[idx].end = end;
    a->recs[idx].value = value;
    return idx;
}

static void jrec_child(JArena* a, uint32_t recIdx, uint32_t child) {
    JRec* r = &a->recs[recIdx];
    if (r->childN == r->childCap) {
        r->childCap = r->childCap ? r->childCap * 2 : 8;
        r->children = realloc(r->children, r->childCap * sizeof(uint32_t));
        if (!r->children) m_fatal("out of memory");
    }
    r->children[r->childN++] = child;
}

static void jrec_entry(JArena* a, uint32_t recIdx, MValue key,
                       uint32_t child) {
    JRec* r = &a->recs[recIdx];
    for (uint32_t i = 0; i < r->entryN; i++)
        if (m_string_eq(m_as_string(r->entries[i].key),
                        m_as_string(key))) {
            r->entries[i].child = child; /* duplicate keys: last wins */
            return;
        }
    if (r->entryN == r->entryCap) {
        r->entryCap = r->entryCap ? r->entryCap * 2 : 8;
        r->entries = realloc(r->entries, r->entryCap * sizeof(JEntry));
        if (!r->entries) m_fatal("out of memory");
    }
    r->entries[r->entryN++] = (JEntry){key, child};
}

static void jarena_free(JArena* a) {
    if (!a) return;
    for (size_t i = 0; i < a->n; i++) {
        free(a->recs[i].entries);
        free(a->recs[i].children);
    }
    free(a->recs);
    free(a);
}

typedef struct {
    const char* p;
    size_t len;
    size_t pos;
    VM* vm; /* for perr() to throw through */
    JArena* arena;      /* null: no reviver — zero bookkeeping */
    uint32_t lastRec;   /* the rec index of the last-parsed value */
    uint32_t depth;     /* native recursion budget */
} JParse;
/* SameValue for JSON leaf values: bitwise double compare with NaN
 * collapsing, string content equality, identity for everything else */
static int j_same_value(MValue a, MValue b) {
    if (m_is_number(a) && m_is_number(b)) {
        double x = m_as_double(a), y = m_as_double(b);
        uint64_t bx, by;
        memcpy(&bx, &x, 8); memcpy(&by, &y, 8);
        if (x != x && y != y) return 1;         /* NaN ≡ NaN */
        if (x == 0.0 && y == 0.0) return bx == by; /* −0 ≠ +0 */
        return x == y;
    }
    if (m_is_string(a) && m_is_string(b))
        return m_string_eq(m_as_string(a), m_as_string(b));
    if (m_is_bool(a) || m_is_sym(a))
        return a == b;
    if (a == M_UNDEFINED || a == M_NULL || b == M_UNDEFINED || b == M_NULL)
        return a == b;
    return a == b; /* objects/arrays: identity */
}

static void perr(JParse* s, const char* what) {
    if (strcmp(what, "end of input") == 0) {
        /* node 26's literal : no position, the exact phrase */
        m_throw_named(s->vm, "SyntaxError", "Unexpected end of JSON input");
    }
    m_throw_named(s->vm, "SyntaxError",
                  "Unexpected %s in JSON at position %zu", what, s->pos);
}

static void pws(JParse* s) {
    while (s->pos < s->len &&
           (s->p[s->pos] == ' ' || s->p[s->pos] == '\t' ||
            s->p[s->pos] == '\n' || s->p[s->pos] == '\r'))
        s->pos++;
}

static uint32_t hex4(JParse* s) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        if (s->pos >= s->len) perr(s, "end of input");
        char c = s->p[s->pos++];
        int d = 0;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else perr(s, "token");
        v = v * 16 + (uint32_t)d;
    }
    return v;
}

static MValue pstring(JParse* s) {
    size_t start = s->pos;
    if (s->pos >= s->len || s->p[s->pos] != '"') perr(s, "token");
    s->pos++;
    /* plain-ASCII fast path (the overwhelming JSON shape): scan to the
     * closing quote; a run with no backslash and no high byte builds
     * its units straight from the wire — one pass, no scratch buffer,
     * no stray escape can hide (backslash leaves the fast path before
     * any byte is consumed) */
    {
        size_t st = s->pos;
        while (s->pos < s->len) {
            unsigned char c = (unsigned char)s->p[s->pos];
            if (c == '"') {
                MString* r = m_string_latin1(s->p + st, (uint32_t)(s->pos - st));
                size_t spanEnd = s->pos + 1;
                s->pos++;
                if (s->arena) {
                    MValue v = m_ptr_value(r);
                    s->lastRec = jrec_push(s->arena, 1, start, spanEnd, v);
                    return v;
                }
                return m_ptr_value(r);
            }
            if (c == '\\' || c >= 0x80) break;
            if (c < 0x20) perr(s, "token"); /* raw control char in a string */
            s->pos++;
        }
        s->pos = st; /* fall back to the escape-aware walk, from the top */
    }
    /* the escape-aware walk builds units : a \u escape lands
     * as its code unit(s) — a high+low pair joins to the astral
     * scalar, a lone \ud800 stays one unit (node: length 1).
     * Raw runs streak through the boundary decode, keeping
     * the WHATWG replacement law for invalid raw bytes. */
    uint16_t* units = NULL;
    size_t ucount = 0, ucap = 0;
    char* rbuf = NULL;
    size_t rlen = 0, rcap = 0;
#define JS_U(c2) \
    do {                                                            \
        if (ucount + 2 > ucap) {                                     \
            ucap = ucap ? ucap * 2 : 16;                             \
            units = realloc(units, ucap * sizeof(uint16_t));         \
            if (!units) m_fatal("out of memory");                    \
        }                                                           \
        units[ucount++] = (uint16_t)(c2);                            \
    } while (0)
#define JS_FLUSH_RAW() \
    do {                                                            \
        if (rlen) {                                                 \
            MString* d = m_string_new(rbuf, (uint32_t)rlen);         \
            for (uint32_t q = 0; q < d->len; q++) JS_U(d->units[q]); \
            rlen = 0;                                               \
        }                                                           \
    } while (0)
    for (;;) {
        if (s->pos >= s->len) {
            free(units); free(rbuf); perr(s, "end of input");
        }
        unsigned char c = (unsigned char)s->p[s->pos++];
        if (c == '"') break;
        if (c < 0x20) { free(units); free(rbuf); perr(s, "token"); } /* raw control char */
        if (c == '\\') {
            if (s->pos >= s->len) {
                free(units); free(rbuf); perr(s, "end of input");
            }
            char e = s->p[s->pos++];
            JS_FLUSH_RAW();
            switch (e) {
                case '"': JS_U('"'); break;
                case '\\': JS_U('\\'); break;
                case '/': JS_U('/'); break;
                case 'b': JS_U(0x08); break;
                case 'f': JS_U(0x0C); break;
                case 'n': JS_U(0x0A); break;
                case 'r': JS_U(0x0D); break;
                case 't': JS_U(0x09); break;
                case 'u': {
                    uint32_t h = hex4(s);
                    if (h >= 0xD800 && h <= 0xDBFF && s->pos + 1 < s->len &&
                        s->p[s->pos] == '\\' && s->p[s->pos + 1] == 'u') {
                        /* the spec pair: \ud83d\ude00 joins into the
                         * astral scalar exactly like the lexer does */
                        size_t sv = s->pos;
                        s->pos += 2;
                        uint32_t lo = hex4(s);
                        if (lo >= 0xDC00 && lo <= 0xDFFF) {
                            uint32_t cp = 0x10000 + ((h - 0xD800) << 10) + (lo - 0xDC00);
                            JS_U(0xD800 + ((cp - 0x10000) >> 10));
                            JS_U(0xDC00 + (cp & 0x3FF));
                        } else {
                            s->pos = sv; /* not a pair: the high stays alone */
                            JS_U(h);
                        }
                    } else {
                        JS_U(h); /* lone highs, lone lows, plain BMP scalars */
                    }
                    break;
                }
                default: {
                    free(units); free(rbuf); perr(s, "token");
                }
            }
        } else {
            if (rlen + 1 > rcap) {
                rcap = rcap ? rcap * 2 : 16;
                rbuf = realloc(rbuf, rcap);
                if (!rbuf) m_fatal("out of memory");
            }
            rbuf[rlen++] = (char)c;
        }
    }
    JS_FLUSH_RAW();
    free(rbuf);
    MString* r = units ? m_string_units(units, (uint32_t)ucount)
                       : m_string_new("", 0);
    free(units);
    if (s->arena) {
        MValue v = m_ptr_value(r);
        s->lastRec = jrec_push(s->arena, 1, start, s->pos, v);
        return v;
    }
    return m_ptr_value(r);
#undef JS_U
#undef JS_FLUSH_RAW
}

static MValue pvalue(JParse* s);

static MValue pnumber(JParse* s) {
    size_t start = s->pos;
    if (s->pos < s->len && s->p[s->pos] == '-') s->pos++;
    if (s->pos >= s->len) perr(s, "end of input");
    if (s->p[s->pos] == '0') {
        s->pos++;
    } else if (s->p[s->pos] >= '1' && s->p[s->pos] <= '9') {
        while (s->pos < s->len && s->p[s->pos] >= '0' && s->p[s->pos] <= '9')
            s->pos++;
    } else {
        perr(s, "token");
    }
    if (s->pos < s->len && s->p[s->pos] == '.') {
        s->pos++;
        if (s->pos >= s->len || s->p[s->pos] < '0' || s->p[s->pos] > '9')
            perr(s, "token");
        while (s->pos < s->len && s->p[s->pos] >= '0' && s->p[s->pos] <= '9')
            s->pos++;
    }
    if (s->pos < s->len && (s->p[s->pos] == 'e' || s->p[s->pos] == 'E')) {
        s->pos++;
        if (s->pos < s->len && (s->p[s->pos] == '+' || s->p[s->pos] == '-'))
            s->pos++;
        if (s->pos >= s->len || s->p[s->pos] < '0' || s->p[s->pos] > '9')
            perr(s, "token");
        while (s->pos < s->len && s->p[s->pos] >= '0' && s->p[s->pos] <= '9')
            s->pos++;
    }
    char buf[64];
    size_t n = s->pos - start;
    if (n >= sizeof buf) perr(s, "token");
    memcpy(buf, s->p + start, n);
    buf[n] = 0;
    MValue v = m_number_value(strtod(buf, NULL));
    if (s->arena) s->lastRec = jrec_push(s->arena, 1, start, s->pos, v);
    return v;
}

static MValue pvalue(JParse* s) {
    pws(s);
    if (s->pos >= s->len) perr(s, "end of input");
    char c = s->p[s->pos];
    /* raw control characters are never legal JSON text (strings carry
     * the same law; escapes like \b are fine — those are two units, not
     * a raw byte) */
    if ((unsigned char)c < 0x20) perr(s, "token");
    if (c == '{') {
        size_t start = s->pos;
        s->pos++;
        MObject* o = m_object_new();
        o->proto = m_object_proto_object(); /* fresh parse objects chain like literals (  law) */
        MValue v0 = m_obj_value(o);
        uint32_t recIdx = J_REC_NONE;
        if (s->arena) recIdx = jrec_push(s->arena, 0, start, 0, v0);
        pws(s);
        if (s->pos < s->len && s->p[s->pos] == '}') {
            s->pos++;
            if (s->arena) s->arena->recs[recIdx].end = s->pos;
            s->lastRec = recIdx;
            return v0;
        }
        for (;;) {
            pws(s);
            MValue key = pstring(s);
            pws(s);
            if (s->pos >= s->len || s->p[s->pos] != ':') perr(s, "token");
            s->pos++;
            if (s->depth >= JSON_NEST_MAX)
                m_throw_named(s->vm, "RangeError",
                              "Maximum call stack size exceeded");
            s->depth++;
            MValue val = pvalue(s);
            s->depth--;
            m_object_set(o, key, val);
            if (s->arena) jrec_entry(s->arena, recIdx, key,
                                     s->lastRec);
            pws(s);
            if (s->pos >= s->len) perr(s, "end of input");
            if (s->p[s->pos] == ',') {
                s->pos++;
                continue;
            }
            if (s->p[s->pos] == '}') {
                s->pos++;
                if (s->arena) s->arena->recs[recIdx].end = s->pos;
                s->lastRec = recIdx;
                return v0;
            }
            perr(s, "token");
        }
    }
    if (c == '[') {
        size_t start = s->pos;
        s->pos++;
        MArray* a = m_array_new();
        MValue v0 = m_arr_value(a);
        uint32_t recIdx = J_REC_NONE;
        if (s->arena) recIdx = jrec_push(s->arena, 0, start, 0, v0);
        pws(s);
        if (s->pos < s->len && s->p[s->pos] == ']') {
            s->pos++;
            if (s->arena) s->arena->recs[recIdx].end = s->pos;
            s->lastRec = recIdx;
            return v0;
        }
        for (;;) {
            if (s->depth >= JSON_NEST_MAX)
                m_throw_named(s->vm, "RangeError",
                              "Maximum call stack size exceeded");
            s->depth++;
            MValue v = pvalue(s);
            s->depth--;
            m_array_set(a, a->len, v);
            if (s->arena) jrec_child(s->arena, recIdx, s->lastRec);
            pws(s);
            if (s->pos >= s->len) perr(s, "end of input");
            if (s->p[s->pos] == ',') {
                s->pos++;
                continue;
            }
            if (s->p[s->pos] == ']') {
                s->pos++;
                if (s->arena) s->arena->recs[recIdx].end = s->pos;
                s->lastRec = recIdx;
                return v0;
            }
            perr(s, "token");
        }
    }
    if (c == '"') return pstring(s);
    if (c == 't') {
        if (s->len - s->pos < 4 || memcmp(s->p + s->pos, "true", 4) != 0)
            perr(s, "token");
        size_t start = s->pos;
        s->pos += 4;
        if (s->arena) s->lastRec = jrec_push(s->arena, 1, start, s->pos, M_TRUE);
        return M_TRUE;
    }
    if (c == 'f') {
        if (s->len - s->pos < 5 || memcmp(s->p + s->pos, "false", 5) != 0)
            perr(s, "token");
        size_t start = s->pos;
        s->pos += 5;
        if (s->arena) s->lastRec = jrec_push(s->arena, 1, start, s->pos, M_FALSE);
        return M_FALSE;
    }
    if (c == 'n') {
        if (s->len - s->pos < 4 || memcmp(s->p + s->pos, "null", 4) != 0)
            perr(s, "token");
        size_t start = s->pos;
        s->pos += 4;
        if (s->arena) s->lastRec = jrec_push(s->arena, 1, start, s->pos, M_NULL);
        return M_NULL;
    }
    if (c == '-' || (c >= '0' && c <= '9')) return pnumber(s);
    perr(s, "token");
    return M_UNDEFINED; /* unreachable */
}

/* the reviver walk (spec InternalizeJSONProperty): children first
 * (bottom-up), then reviver.call(holder, name, value); a returned
 * undefined deletes the property (an array index leaves a hole, the
 * length stays). The freshly-parsed tree is plain data — Get goes
 * through the VM-aware Get anyway (accessors can only appear once
 * user code runs, which is after this walk's Get on the child) */
static MValue j_internalize(VM* vm, MValue reviver, MValue holder,
                            MValue name, JArena* arena, uint32_t rec) {
    MValue val = m_vm_get_prop_key(vm, holder, name);
    JRec* rp = (arena && rec != J_REC_NONE) ? &arena->recs[rec] : NULL;
    int recMatches = rp && j_same_value(rp->value, val);
    if (m_is_arr(val)) {
        MArray* a = m_as_arr(val);
        for (uint32_t i = 0; i < a->len; i++) {
            char ib[12];
            int n = snprintf(ib, sizeof ib, "%u", i);
            MValue k = m_ptr_value(m_string_new(ib, (uint32_t)n));
            /* the reviver always runs (spec); only the final
             * CreateDataProperty/[[Delete]] are dropped when the own
             * index is non-configurable (idxAttrs tier) */
            uint32_t child = (recMatches && i < rp->childN)
                ? rp->children[i]
                : J_REC_NONE;
            MValue newEl = j_internalize(vm, reviver, val, k,
                                         arena, child);
            int configurable = 1;
            if (a->idxAttrs) {
                int isAcc;
                uint8_t at = m_object_own_attrs(a->idxAttrs, k, &isAcc);
                int own = m_object_find(a->idxAttrs, k) ||
                          m_object_find_accessor(a->idxAttrs, k);
                if (own && !(at & MP_CONFIGURABLE)) configurable = 0;
            }
            if (!configurable) continue;
            if (newEl == M_UNDEFINED) a->items[i] = M_HOLE;
            else a->items[i] = newEl;
        }
    } else if (m_is_obj(val)) {
        /* snapshot the own enumerable string-key list first — the walk
         * mutates (delete/recreate) as it goes */
        MArray* keys = m_array_new();
        MEnumCursor ec = {0};
        MEnumItem it;
        MObject* o = m_as_obj(val);
        while (m_enum_next(o, &ec, &it)) {
            if (!m_is_string(it.key)) continue;
            if (!m_prop_enumerable(o, it.key)) continue;
            m_array_set(keys, keys->len, it.key);
        }
        for (uint32_t i = 0; i < keys->len; i++) {
            MValue k = keys->items[i];
            uint32_t child = J_REC_NONE;
            if (recMatches)
                for (uint32_t e = 0; e < rp->entryN; e++) {
                    MValue ek = rp->entries[e].key;
                    if (m_string_eq(m_as_string(ek), m_as_string(k))) {
                        child = rp->entries[e].child;
                        break;
                    }
                }
            MValue newEl = j_internalize(vm, reviver, val, k,
                                         arena, child);
            if (newEl == M_UNDEFINED) {
                m_vm_delete_prop_quiet(val, k); /* val.[[Delete]] — silent */
            } else {
                /* CreateDataProperty, silently ignored when the own
                 * property exists and is non-configurable */
                MObject* vo = m_as_obj(val);
                int isAcc;
                uint8_t at = m_object_own_attrs(vo, k, &isAcc);
                int own = m_object_find(vo, k) || m_object_find_accessor(vo, k);
                if (own && !(at & MP_CONFIGURABLE)) continue;
                m_object_set(vo, k, newEl);
            }
        }
    }
    /* the context object (spec: a fresh OrdinaryObject per call;
     * .source only when the value is a literal leaf whose record still
     * matches the current value — the SameValue gate) */
    MObject* ctxO = m_object_new();
    ctxO->proto = m_object_proto_object();
    if (recMatches && rp->isLeaf) {
        size_t cs = rp->start, ce = rp->end;
        MString* source = m_string_new(arena->src + cs,
                                       (uint32_t)(ce - cs));
        m_object_set(ctxO, m_ptr_value(m_string_new("source", 6)),
                     m_ptr_value(source));
    }
    MValue argv[3] = { name, val, m_obj_value(ctxO) };
    return m_call_value(vm, reviver, holder, argv, 3);
}

static MValue native_json_parse(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    /* node: JSON.parse() coerces undefined → "undefined" → SyntaxError */
    MValue textArg = argc == 0 ? M_UNDEFINED : args[0];
    /* node ToString-coerces the argument —
     * JSON.parse(5) is 5, true, null, and lone-array elements parse
     * their string form; undefined/NaN/Infinity inputs carry the
     * quoted-shortform error text. The per-state token/line/column
     * message family beyond this stays out-of-profile */
    MString* src = m_as_string(m_vm_to_string(vm, textArg)); /* spec: ToString(text) */
    {
        static const char* kWhole[] = {
            "undefined", "NaN", "Infinity", "-Infinity", NULL,
        };
        for (int i = 0; kWhole[i]; i++) {
            size_t kl = strlen(kWhole[i]);
            int eq = src->len == kl;
            for (size_t k = 0; eq && k < kl; k++)
                if (src->units[k] != (uint16_t)kWhole[i][k]) eq = 0;
            if (eq)
                m_throw_named(vm, "SyntaxError",
                              "\"%s\" is not valid JSON", kWhole[i]);
        }
        uint32_t nonws = 0;
        for (uint32_t i = 0; i < src->len; i++) {
            uint16_t ch = src->units[i];
            if (ch != ' ' && ch != '\t' && ch != '\n' && ch != '\r')
                nonws++;
        }
        if (nonws == 0)
            m_throw_named(vm, "SyntaxError", "Unexpected end of JSON input");
    }
    char* jsonUtf8 = m_str_utf8dup(src);
    int wantRec = argc > 1 && m_is_fn(args[1]);
    JArena* arena = NULL;
    if (wantRec) {
        arena = malloc(sizeof *arena);
        arena->recs = NULL; arena->n = 0; arena->cap = 0;
        arena->src = jsonUtf8; arena->srcLen = strlen(jsonUtf8);
    }
    JParse s = {jsonUtf8, strlen(jsonUtf8), 0, vm, arena, J_REC_NONE, 0};
    MValue v = pvalue(&s);
    uint32_t rootRec = s.lastRec;
    pws(&s);
    int overrun = s.pos != s.len;
    if (overrun) {
        /* NB: a parse-time SyntaxError leaks the arena — exceptional
         * path, the engine keeps running after the catch */
        jarena_free(arena);
        free(jsonUtf8);
        perr(&s, "token");
    }
    if (argc > 1 && m_is_fn(args[1])) {
        /* the root holder {"": value}: Get(holder, "") is the parsed
         * value, and the reviver's receiver at the root call */
        MObject* holderO = m_object_new();
        holderO->proto = m_object_proto_object();
        m_object_set(holderO, m_ptr_value(m_string_new("", 0)), v);
        v = j_internalize(vm, args[1], m_obj_value(holderO),
                          m_ptr_value(m_string_new("", 0)),
                          arena, rootRec);
    }
    jarena_free(arena);
    free(jsonUtf8);
    return v;
}

/* — JSON.isRawJSON / JSON.rawJSON (source-text access) —
 * A rawJSON object is OrdinaryObjectCreate(null, [[IsRawJSON]]) with
 * an enumerable "rawJSON" own property carrying the exact text,
 * integrity-level frozen (non-writable, non-configurable, stays
 * enumerable). mikro's [[IsRawJSON]] is a "\x01IsRawJSON" hidden
 * slot (the \x01-prefix internal-key law). JSON.stringify emits the
 * rawJSON own property verbatim (spec SerializeJSONProperty step 4,
 * after toJSON + replacer — the consults run first, node-true). */
static int is_raw_json(MValue v) {
    if (!m_is_obj(v)) return 0;
    return m_object_find(m_as_obj(v),
                         m_ptr_value(m_string_new("\x01IsRawJSON", 11))) != NULL;
}

static MValue native_json_is_raw_json(VM* vm, MValue thisv,
                                      MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    MValue o = argc >= 1 ? args[0] : M_UNDEFINED;
    return is_raw_json(o) ? M_TRUE : M_FALSE;
}

static MValue native_json_raw_json(VM* vm, MValue thisv,
                                   MValue* args, uint32_t argc) {
    (void)thisv;
    MValue text = argc == 0 ? M_UNDEFINED : args[0];
    MString* src = m_as_string(m_vm_to_string(vm, text));
    /* SyntaxError: empty, or a first/last 09/0A/0D/20 code unit
     * (the outer-ws law — stricter than JSON.parse) */
    if (src->len == 0)
        m_throw_named(vm, "SyntaxError",
                      "Unexpected end of JSON input");
    uint16_t first = src->units[0], last = src->units[src->len - 1];
    if (first == 0x09 || first == 0x0A || first == 0x0D || first == 0x20 ||
        last == 0x09 || last == 0x0A || last == 0x0D || last == 0x20)
        m_throw_named(vm, "SyntaxError",
                      "Unexpected whitespace in rawJSON at position %u",
                      (unsigned)((first == 0x09 || first == 0x0A ||
                                  first == 0x0D || first == 0x20) ? 0
                                 : src->len - 1));
    char* jsonUtf8 = m_str_utf8dup(src);
    JParse s = {jsonUtf8, strlen(jsonUtf8), 0, vm, NULL, J_REC_NONE, 0};
    MValue v = pvalue(&s);
    pws(&s);
    int overrun = s.pos != s.len;
    int badRoot = m_is_obj(v) || m_is_arr(v);
    free(jsonUtf8);
    if (overrun) perr(&s, "token");
    if (badRoot)
        m_throw_named(vm, "SyntaxError",
                      "The outermost value in a rawJSON must not be an object or array");
    MObject* o = m_object_new(); /* proto null — OrdinaryObjectCreate(null) */
    MValue rjk = m_ptr_value(m_string_new("rawJSON", 7));
    m_object_set(o, rjk, m_ptr_value(src)); /* enumerable: true (default) */
    m_object_set(o, m_ptr_value(m_string_new("\x01IsRawJSON", 11)), M_TRUE);
    /* SetIntegrityLevel(frozen): strip MP_WRITABLE|MP_CONFIGURABLE */
    o->extensible = 0;
    o->frozen = 1;
    for (uint32_t i = 0; i < o->count; i++)
        o->props[i].attrs &= (uint8_t)~(MP_WRITABLE | MP_CONFIGURABLE);
    for (uint32_t i = 0; i < o->accCount; i++)
        o->accs[i].attrs &= (uint8_t)~MP_CONFIGURABLE;
    return m_obj_value(o);
}

static const MNativeEntry kJsonNatives[] = {
    {"parse", native_json_parse},
    {"stringify", native_json_stringify},
    {"rawJSON", native_json_raw_json},
    {"isRawJSON", native_json_is_raw_json},
};

/* — InstallErrorCause (spec ES2022 sec-installerrorcause): options an
 * Object; an own or inherited (proto-chain) "cause" property (checked
 * without firing accessors) mints an own 'cause' data property with
 * value = ? Get(options, "cause") — an accessor fires here, an abrupt
 * Get travels raw. Attributes {w:true, e:false, c:true}. */
static void install_error_cause(VM* vm, MObject* o, MValue* args,
                                uint32_t argc, uint32_t idx) {
    if (argc <= idx) return;
    MValue opts = args[idx];
    if (!spec_is_object(opts)) return;
    MValue ck = m_ptr_value(m_string_ascii("cause"));
    if (!value_has_string_prop(vm, opts, ck)) return;
    MValue cause = get_prop_key(vm, opts, ck); /* abrupt travels raw */
    m_object_set(o, ck, cause);
    m_object_set_attrs(o, ck, MP_WRITABLE | MP_CONFIGURABLE);
}

/* — Error: the native constructor — */

static MValue make_error_object(VM* vm, MValue thisv, MValue* args,
                                uint32_t argc, const char* name, size_t nameLen) {
    MObject* o;
    if (m_is_obj(thisv)) {
        o = m_as_obj(thisv); /* construct mode: OP_NEW made the object and
                                wired the proto before calling us */
    } else {
        /* plain-call mode: Error("msg") constructs exactly like
         * new Error("msg") — the prototype is the per-kind methods
         * object (node-true: Error() instanceof Error) */
        o = m_object_new();
        MObject* kp = m_vm_kind_proto(vm, name);
        if (kp) o->proto = kp;
    }
    MString* msgName = m_string_new("message", 7);
    /* spec: if message is not undefined, msg = ? ToString(message) —
     * object messages walk the protocol (abrupts propagate raw); an
     * undefined message leaves no own property — the prototype
     * chain carries the empty string (node's own keys are [stack]) */
    MString* msg = argc > 0 && args[0] != M_UNDEFINED
                       ? m_as_string(m_vm_to_string(vm, args[0]))
                       : NULL;
    /* spec truth (probes): message/name are writable,
     * non-enumerable, configurable — JSON.stringify(new Error) is {}
     * and Object.keys is [] in node */
    MValue msgKey = m_ptr_value(msgName);
    if (msg) {
        m_object_set(o, msgKey, m_ptr_value(msg));
        m_object_set_attrs(o, msgKey, MP_WRITABLE | MP_CONFIGURABLE);
    }
    MValue nameKey = m_ptr_value(m_string_new("name", 4));
    MString* nameVal = m_string_new(name, (uint32_t)nameLen);
    m_object_set(o, nameKey, m_ptr_value(nameVal));
    m_object_set_attrs(o, nameKey, MP_WRITABLE | MP_CONFIGURABLE);
    o->isErrorObject = 1; /* inspect renders `Name: message`  */
    install_error_cause(vm, o, args, argc, 1);
    return m_obj_value(o);
}

static MValue native_error_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    return make_error_object(vm, thisv, args, argc, "Error", 5);
}

/* Error.prototype.toString: the
 * family's ToString law — "name: message", name defaulting to "Error",
 * the bare name when the message is empty; non-string name and message
 * values stringify (spec). The whole error family inherits it (each
 * kind's methods-proto chains to the Error-level proto) */
static MValue native_error_to_string(VM* vm, MValue thisv, MValue* args,
                                     uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError",
                      "Error.prototype.toString called on non-object");
    /* spec: Get(O, "name") and Get(O, "message") — the absorbed Get
     * (accessors invoke, abrupts propagate raw through the unwind) */
    MValue nameV = m_vm_get_prop(vm, thisv, "name");
    MValue msgV = m_vm_get_prop(vm, thisv, "message");
    /* ToString of each — the throwing tier (a Symbol message is a TypeError,
     * the spec's ToPrimitive order honors object messages) */
    MString* nm;
    if (nameV == M_UNDEFINED) nm = m_string_ascii("Error");
    else nm = m_as_string(m_vm_to_string(vm, nameV));
    MString* ms;
    if (msgV == M_UNDEFINED) ms = m_string_ascii("");
    else ms = m_as_string(m_vm_to_string(vm, msgV));
    if (nm->len == 0) return m_ptr_value(m_string_units(ms->units, ms->len)); /* bare message */
    if (ms->len == 0) return m_ptr_value(m_string_units(nm->units, nm->len)); /* bare name */
    char* buf = malloc((size_t)nm->len + 2 + ms->len);
    if (!buf) m_fatal("out of memory");
    for (uint32_t i = 0; i < nm->len; i++) buf[i] = (char)nm->units[i];
    buf[nm->len] = ':';
    buf[nm->len + 1] = ' ';
    for (uint32_t i = 0; i < ms->len; i++)
        buf[nm->len + 2 + i] = (char)ms->units[i];
    MString* out = m_string_new(buf, nm->len + ms->len + 2);
    free(buf);
    return m_ptr_value(out);
}

static const MNativeEntry kErrorMethodNatives[] = {
    {"toString", native_error_to_string},
};

#define TYPED_ERROR_CTOR(LOWER, NAME) \
    static MValue native_##LOWER##_error_ctor(VM* vm, MValue thisv,           \
                                              MValue* args, uint32_t argc) {  \
        return make_error_object(vm, thisv, args, argc, NAME, sizeof NAME - 1); \
    }
TYPED_ERROR_CTOR(type, "TypeError")
TYPED_ERROR_CTOR(range, "RangeError")
TYPED_ERROR_CTOR(syntax, "SyntaxError")
TYPED_ERROR_CTOR(ref, "ReferenceError")
TYPED_ERROR_CTOR(eval, "EvalError")
TYPED_ERROR_CTOR(uri, "URIError")

/* — Symbol: the unique-identity primitive, spec-shaped —
 *
 * Value kind in value.h (M_TAG_SYMBOL). This tier ships the value
 * complete: ctor (call only — vm.c's OP_NEW rejects constructing it),
 * description, toString/valueOf on the prototype (installed via the
 * registry segments like any receiver), the for/keyFor registry, and
 * the well-known registrations (data props on the Symbol function,
 * installed by vm.c's init from m_symbol_wellknowns). Symbol-keyed
 * properties stay loud: the identity-matched object-key tier is not
 * available, so A[s] throws rather than lying "undefined". */
static MValue native_symbol_ctor(VM* vm, MValue thisv,
                                 MValue* args, uint32_t argc) {
    (void)vm;
    (void)thisv;
    const char* desc = NULL;
    char* scratchDesc = NULL;
    if (argc > 0 && args[0] != M_UNDEFINED) {
        /* spec: ToString(description) — a Symbol argument throws the
         * implicit-conversion TypeError (String(s) alone stays legal) */
        if (m_is_sym(args[0]))
            m_throw_named(vm, "TypeError",
                          "Cannot convert a Symbol value to a string");
        scratchDesc = m_str_utf8dup(m_as_string(m_vm_to_string(vm, args[0]))); /* ToString */
        desc = scratchDesc;
    }
    MSymbol* sy = m_symbol_new(desc); /* copies the desc bytes now */
    free(scratchDesc);
    return m_sym_value(sy);
}

static MValue native_symbol_for(VM* vm, MValue thisv,
                                MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0) m_throw_named(vm, "TypeError", "Symbol.for requires a key");
    char* symKey = m_str_utf8dup(m_as_string(m_vm_to_string(vm, args[0])));
    MSymbol* r = m_symbol_for(symKey);
    free(symKey);
    return m_sym_value(r);
}

static MValue native_symbol_keyFor(VM* vm, MValue thisv,
                                   MValue* args, uint32_t argc) {
    (void)thisv;
    /* spec Symbol.keyFor: any non-symbol argument throws TypeError —
     * symbol wrappers included (a wrapper is an object, not a symbol;
     * node 26 wording "<v> is not a symbol") */
    if (argc == 0 || !m_is_sym(args[0]))
        m_throw_named(vm, "TypeError", "is not a symbol");
    const char* out = NULL;
    MSymbol* sp = m_as_sym(args[0]);
    if (m_symbol_key_for(sp, &out)) {
        size_t n = strlen(out);
        return m_ptr_value(m_string_new(out, (uint32_t)n));
    }
    return M_UNDEFINED;
}

/* Symbol.prototype.description: the getter mirrors spec — undefined for
 * the no-description symbol and for non-symbol receivers it throws */
static MValue native_symbol_description(VM* vm, MValue thisv,
                                        MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    MValue prim = m_this_symbol_value(vm, thisv, "description");
    MSymbol* s = m_as_sym(prim);
    if (!s->desc) return M_UNDEFINED;
    return m_ptr_value(m_string_new(s->desc, (uint32_t)strlen(s->desc)));
}

static MValue native_symbol_toString(VM* vm, MValue thisv,
                                     MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    MValue prim = m_this_symbol_value(vm, thisv, "toString");
    MSymbol* s = m_as_sym(prim);
    /* "Symbol(desc)" — the desc part empty for Symbol() */
    size_t n = 8 + (s->desc ? strlen(s->desc) : 0);
    char* buf = malloc(n + 1);
    if (!buf) m_fatal("out of memory");
    if (s->desc) snprintf(buf, n + 1, "Symbol(%s)", s->desc);
    else snprintf(buf, n + 1, "Symbol()");
    MString* out = m_string_new(buf, (uint32_t)n);
    free(buf);
    return m_ptr_value(out);
}

static MValue native_symbol_valueOf(VM* vm, MValue thisv,
                                    MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    return m_this_symbol_value(vm, thisv, "valueOf");
}

static const MNativeEntry kSymbolCtorNatives[] = {
    {"Symbol", native_symbol_ctor},
};
static const MNativeEntry kSymbolStatics[] = {
    {"for", native_symbol_for},
    {"keyFor", native_symbol_keyFor},
};
/* Symbol.prototype [ @@toPrimitive ] (spec 20.4.4.1) — planted
 * symbol-keyed by vm.c's init (native_in_segment_str("@@toPrimitive"));
 * thisSymbolValue: the raw symbol, the protocol's answer */
static MValue native_symbol_to_primitive(VM* vm, MValue thisv,
                                         MValue* args, uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    return m_this_symbol_value(vm, thisv, "Symbol.prototype[Symbol.toPrimitive]");
}
static const MNativeEntry kSymbolMethods[] = {
    {"toString", native_symbol_toString},
    {"valueOf", native_symbol_valueOf},
    {"description", native_symbol_description}, /* planted as an
                                                    accessor: accessed,
                                                    never called */
    {"@@toPrimitive", native_symbol_to_primitive}, /* symbol-keyed plant */
};

/* well-known symbols: name -> fresh identity, installed as data
 * properties on the Symbol function at init (vm.c reads this table);
 * descriptions are "Symbol.iterator"-shaped, per spec */
const char* const* m_symbol_wellknowns(uint32_t* count) {
    static const char* const kWellKnowns[] = {
        "iterator", "asyncIterator",  "hasInstance", "isConcatSpreadable",
        "match",    "matchAll",       "replace",     "search",
        "split",    "species",        "toPrimitive", "toStringTag",
        "unscopables", "dispose",      "asyncDispose",
    };
    *count = sizeof kWellKnowns / sizeof kWellKnowns[0];
    return kWellKnowns;
}

static const MNativeEntry kErrorNatives[] = {
    {"Error", native_error_ctor},
};
static const MNativeEntry kTypeErrorNatives[] = {
    {"TypeError", native_type_error_ctor},
};
static const MNativeEntry kRangeErrorNatives[] = {
    {"RangeError", native_range_error_ctor},
};
static const MNativeEntry kSyntaxErrorNatives[] = {
    {"SyntaxError", native_syntax_error_ctor},
};
static const MNativeEntry kRefErrorNatives[] = {
    {"ReferenceError", native_ref_error_ctor},
};
static const MNativeEntry kEvalErrorNatives[] = {
    {"EvalError", native_eval_error_ctor},
};
static const MNativeEntry kUriErrorNatives[] = {
    {"URIError", native_uri_error_ctor},
};

/* — AggregateError — the V8-v24-measured shape: constructs with or
 * without `new` (both full instances satisfying instanceof), errors is
 * an iterable (arrays, sets, map-entry pairs) stored as a fresh array;
 * non-iterables throw V8's exact TypeError text. Strings are excluded
 * from the iterable set deliberately: their iteration is UTF-16 code
 * units (the strings tier), so accepting them would be a
 * silent-wrong instead of a loud error. */
static MValue native_aggregate_error_ctor(VM* vm, MValue thisv,
                                          MValue* args, uint32_t argc) {
    MObject* o;
    if (m_is_obj(thisv)) {
        o = m_as_obj(thisv); /* OP_NEW made the object and wired the
                                AggregateError proto table before us */
    } else {
        o = m_object_new();
        int gi = host_global_index("AggregateError");
        MValue gv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
        if (m_is_fn(gv)) {
            FnProp* fp = fnprops_find(m_as_fn(gv));
            if (fp && fp->proto) o->proto = fp->proto;
        }
    }
    /* spec order (19.3.1.1): ToString(message) runs before the errors
     * iterable is consumed (node and the Sequence test pin this — and a
     * throwing toString aborts construction without driving @@iterator) */
    MValue msgVal = M_UNDEFINED;
    int hasMsg = (argc > 1 && args[1] != M_UNDEFINED);
    if (hasMsg) msgVal = m_vm_to_string(vm, args[1]);
    MArray* errs = m_array_new();
    if (argc > 0 && args[0] != M_UNDEFINED) {
        MValue items = args[0];
        if (iter_is_iterable(vm, items)) {
            /* spec 19.3.1.1: errors is an Iterable — drive @@iterator
             * like any consumer (arrays, sets, map [k,v] pairs, strings,
             * generators, custom iterators with throwing accessors on
             * the result — the t262 abstract closures exercise all) */
            iter_collect(vm, items, errs);
        } else {
            const char* tn = m_is_number(items) ? "number"
                           : m_is_bool(items) ? "boolean"
                           : m_is_sym(items) ? "symbol" : "object";
            MString* shown = m_value_string(items);
            char* sv = m_str_utf8dup(shown);
            if (m_is_number(items) || m_is_bool(items))
                m_throw_named(vm, "TypeError",
                              "%s %s is not iterable (cannot read "
                              "property Symbol(Symbol.iterator))",
                              tn, sv);
            free(sv);
            m_throw_named(vm, "TypeError",
                          "%s is not iterable (cannot read property "
                          "Symbol(Symbol.iterator))",
                          tn);
        }
    } else {
        /* V8 truth measured: errors is mandatory — an absent/undefined
         * errors is the non-iterable TypeError, not a default [] */
        m_throw_named(vm, "TypeError",
                      "undefined is not iterable (cannot read property "
                      "Symbol(Symbol.iterator))");
    }
    /* spec truth (probes): errors/message/name all writable,
     * non-enumerable, configurable — JSON.stringify is {} like node */
    MValue errKey = m_ptr_value(m_string_new("errors", 6));
    m_object_set(o, errKey, m_arr_value(errs));
    m_object_set_attrs(o, errKey, MP_WRITABLE | MP_CONFIGURABLE);
    MValue msgKey = m_ptr_value(m_string_new("message", 7));
    if (hasMsg) {
        /* an undefined message leaves no own property (the prototype
         * carries ""); a defined message was already ToString'd above */
        m_object_set(o, msgKey, msgVal);
        m_object_set_attrs(o, msgKey, MP_WRITABLE | MP_CONFIGURABLE);
    }
    MValue nameKey = m_ptr_value(m_string_new("name", 4));
    m_object_set(o, nameKey,
                 m_ptr_value(m_string_new("AggregateError", 14)));
    m_object_set_attrs(o, nameKey, MP_WRITABLE | MP_CONFIGURABLE);
    o->isErrorObject = 1; /* inspect renders `AggregateError: msg` */
    install_error_cause(vm, o, args, argc, 2);
    return m_obj_value(o);
}

static const MNativeEntry kAggregateErrorNatives[] = {
    {"AggregateError", native_aggregate_error_ctor},
};

/* — String / Number globals — */

static MValue native_string_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* plain call: ToString per spec (strings borrow, others fresh-allocate);
     * [[Construct]]: a String wrapper (spec §21.1.1.1) */
    MValue prim = argc == 0 ? M_UNDEFINED : args[0];
    MValue s = argc == 0 ? m_ptr_value(m_string_new("", 0))
                         : (m_is_sym(prim)
                            ? m_ptr_value(m_value_string(prim)) /* explicit law */
                            : m_vm_to_string(vm, prim));
    if (m_vm_native_construct(vm))
        return m_mint_wrapper(vm, thisv, s, m_vm_kind_proto(vm, "String"));
    return s;
}

static MValue native_number_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* plain call: ToNumber per spec; [[Construct]]: a Number wrapper
     * (spec §21.1.1.1 / §21.4.2.1) */
    double d = argc == 0 ? 0.0 : m_to_number_value(vm, args[0]);
    if (m_vm_native_construct(vm))
        return m_mint_wrapper(vm, thisv, m_number_value(d),
                              m_vm_kind_proto(vm, "Number"));
    return m_number_value(d);
}

/* Number.prototype.valueOf — thisNumberValue, the slot double */
static MValue native_number_value_of(VM* vm, MValue thisv, MValue* args,
                                     uint32_t argc) {
    (void)args; (void)argc;
    return m_number_value(m_this_number_value(vm, thisv, "valueOf"));
}

/* — Number.prototype.toFixed(fractionDigits) — spec-shaped:
 * digits 0–100 (RangeError outside, V8's exact bound), undefined → 0;
 * NaN/±Infinity use their plain forms; |x| >= 1e21 is plain ToString
 * (spec). The decimal rendering uses the C library's exact-binary
 * %.*f (correct for every representable value); the spec's decimal-tie
 * rule (choose the larger n) can differ on exact .5 midpoints — the
 * only such doubles are the binary halves, documented divergence. */
static MValue native_number_toFixed(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    double d = m_this_number_value(vm, thisv, "toFixed");
    int digits = 0;
    if (argc > 0 && args[0] != M_UNDEFINED) {
        /* spec: ToInteger first (trunc toward zero; NaN → +0), then the
         * 0–100 range check — fractional digits truncate instead of
         * throwing (node: toFixed(-0.1) is "0", toFixed(3.9) is digits 3) */
        double dr = m_to_number_value(vm, args[0]);
        double t = isnan(dr) ? 0 : trunc(dr);
        if (t < 0 || t > 100)
            m_throw_named(vm, "RangeError",
                          "toFixed() digits argument must be between 0 "
                          "and 100");
        digits = (int)t;
    }
    if (isnan(d)) return m_ptr_value(m_string_new("NaN", 3));
    if (isinf(d))
        return m_ptr_value(m_string_new(d > 0 ? "Infinity" : "-Infinity",
                                         d > 0 ? 8 : 9));
    double mag = d < 0 ? -d : d;
    if (mag >= 1e21) return m_ptr_value(m_value_string(m_number_value(d)));
    /* Exact-binary rounding: C libraries round %.Nf on the decimal
     * text (Apple's rounds .5-text up), while the spec rounds the
     * double's exact binary value — (2.675).toFixed(2) is "2.67" (the
     * double is 2.674999…98), and (2.5).toFixed(0) is "3" (the tie
     * goes away from zero). %.100f prints the exact expansion; string-
     * rounding that at position N is exact for every representable
     * value, probe-proven both directions against V8. */
    {
        char exact[320];
        snprintf(exact, sizeof exact, "%.100f", mag);
        char* dot = strchr(exact, '.');
        if (dot && (int)(dot - exact) + 1 + digits < (int)sizeof exact) {
            size_t cut = (size_t)(dot - exact) + 1 + digits;
            char* rest = exact + cut;
            /* verdict: the double is >= the exact half iff its first
             * dropped digit is >= 5 — and the exact half itself rounds
             * away from zero (mag >= 0), so any rest[0] >= '5' goes up */
            int up = (*rest != '\0' && rest[0] >= '5');
            char out[160];
            size_t o = 0;
            if (d < 0) out[o++] = '-';
            memcpy(out + o, exact, cut); /* sign-less: ip + '.' + N digits */
            o += cut;
            if (up) {
                /* carry into the rendered digits; digStart is the sign
                 * barrier (a lone-digit positive part must still carry:
                 * (2.5).toFixed(0) === "3") */
                size_t digStart = (d < 0) ? 1u : 0u;
                size_t last = o;
                int carried = 0;
                while (last > digStart) {
                    last--;
                    if (out[last] == '.') continue;
                    if (out[last] == '9') { out[last] = '0'; continue; }
                    out[last]++;
                    carried = 1;
                    break;
                }
                if (!carried) {
                    /* every digit was 9: 9.5 -> "10", 99.99->(1)->"100.0";
                     * shift right and plant a '1' after the sign */
                    memmove(out + digStart + 1, out + digStart,
                            o - digStart);
                    out[digStart] = '1';
                    o++;
                }
            }
            out[o] = '\0';
            /* trim the trailing '.' of digits == 0 */
            if (digits == 0 && out[o - 1] == '.') out[o - 1] = '\0';
            return m_ptr_value(m_string_new(out, (uint32_t)strlen(out)));
        }
    }
    char buf[160];
    snprintf(buf, sizeof buf, "%.*f", digits, d);
    return m_ptr_value(m_string_new(buf, (uint32_t)strlen(buf)));
}

/* — Number.prototype.toExponential(fractionDigits) /
 * Number.prototype.toPrecision(precision) — spec-shaped (es §21.1.3.2,
 * §21.1.3.5): ToIntegerOrInfinity first, the range checks (0–100 /
 * 1–100), NaN/±Infinity use their plain forms; the decimal rendering
 * rides the C library's correctly-rounded `%.100e` (exact digits for
 * positions ≤ 101) with string-rounding at the cut — the same
 * exact-binary pattern toFixed uses — ties go away from zero (the
 * spec's "pick the larger intSignificand" rule). The shortest
 * round-trip digits for the undefined-fractionDigits path come from a
 * `%.Ng`+strtod search, mirroring Number::toString's own digit law. */
static int shortest_decimal(double d, char* digitsOut) {
    char buf[64];
    for (int prec = 1; prec <= 17; prec++) {
        snprintf(buf, sizeof buf, "%.*g", prec, d);
        if (strtod(buf, NULL) == d) break;
    }
    const char* p = buf;
    if (*p == '-') p++;
    char digits[24]; int k = 0, before = 0, X = 0, sawExp = 0;
    int sawPoint = 0;
    for (; *p; p++) {
        if (*p == '.') { sawPoint = 1; continue; }
        if (*p == 'e' || *p == 'E') { X = (int)strtol(p + 1, NULL, 10); sawExp = 1; break; }
        digits[k++] = *p;
        if (!sawPoint) before++;
    }
    digits[k] = '\0'; /* the terminator travels through the memmove */
    int lz = 0;
    while (lz < k && digits[lz] == '0') lz++;
    if (lz == k) { digitsOut[0] = '0'; digitsOut[1] = 0; return 0; }
    int expLead = (sawExp ? X + before - 1 : before - 1) - lz;
    memmove(digits, digits + lz, (size_t)(k - lz) + 1);
    strcpy(digitsOut, digits);
    return expLead;
}

/* the shared finite-nonzero renderer core: exact digits from `%.100e`,
 * rounded at `cut` (ties away from zero), laid out in the spec's fixed
 * or exponential forms. `cut` is the number of significant digits to
 * keep. Returns the rendered MString (sign-prefixed by the caller). */
static void render_sig_digits(const char* exact, int cut, int* carryOut,
                              char* digitsOut) {
    /* exact is "d.ddddde±XX" — one leading digit, 100 fraction digits.
     * The dig buffer is zero-initialized so positions beyond the
     * exact expansion read as ASCII '0' (the expansions terminate) */
    memset(digitsOut, '0', 128);
    memcpy(digitsOut, exact, 1);
    memcpy(digitsOut + 1, strchr(exact, '.') + 1, 100);
    int up = (digitsOut[cut] >= '5');
    if (up) {
        int i = cut - 1;
        for (;;) {
            if (i < 0) { *carryOut = 1; return; }
            digitsOut[i]++;
            if (digitsOut[i] <= '9') { *carryOut = 0; return; }
            digitsOut[i] = '0';
            i--;
        }
    }
    *carryOut = 0;
}

static MValue native_number_toExponential(VM* vm, MValue thisv,
                                          MValue* args, uint32_t argc) {
    /* spec order: ThisNumberValue → ToIntegerOrInfinity (the ToNumber
     * coercion is observable — valueOf can throw — and is independent
     * of the receiver's finiteness) → non-finite early return → the
     * fractionCount validity + range checks */
    double d = m_this_number_value(vm, thisv, "toExponential");
    double t = 0;
    int haveDigits = 0;
    if (argc > 0 && args[0] != M_UNDEFINED) {
        double dr = m_to_number_value(vm, args[0]);
        t = isnan(dr) ? 0 : trunc(dr);
        haveDigits = 1;
    }
    if (isnan(d)) return m_ptr_value(m_string_new("NaN", 3));
    if (isinf(d))
        return m_ptr_value(m_string_new(d > 0 ? "Infinity" : "-Infinity",
                                         d > 0 ? 8 : 9));
    int digits = 0;
    if (haveDigits) {
        if (isinf(t))
            m_throw_named(vm, "RangeError",
                          "toExponential() digits argument exceeds the "
                          "maximum of 100");
        if (t < 0 || t > 100)
            m_throw_named(vm, "RangeError",
                          "toExponential() digits argument must be "
                          "between 0 and 100");
        digits = (int)t;
    }
    char out[200];
    size_t o = 0;
    int neg = 0;
    double mag = fabs(d);
    if (mag == 0.0) {
        if (neg) out[o++] = '-';
        out[o++] = '0';
        if (haveDigits && digits > 0) {
            out[o++] = '.';
            for (int i = 0; i < digits; i++) out[o++] = '0';
        }
        out[o++] = 'e'; out[o++] = '+'; out[o++] = '0';
        out[o] = '\0';
        return m_ptr_value(m_string_new(out, (uint32_t)o));
    }
    neg = d < 0;
    if (!haveDigits) {
        /* the "as many digits as necessary" form — the shortest
         * round-trip digits laid out in exponential notation */
        char digitsBuf[24];
        int expLead = shortest_decimal(mag, digitsBuf);
        if (neg) out[o++] = '-';
        out[o++] = digitsBuf[0];
        int len = (int)strlen(digitsBuf);
        if (len > 1) {
            out[o++] = '.';
            for (int j = 1; j < len; j++) out[o++] = digitsBuf[j];
        }
        out[o++] = 'e';
        if (expLead >= 0) { out[o++] = '+'; }
        else { out[o++] = '-'; expLead = -expLead; }
        char eb[16];
        snprintf(eb, sizeof eb, "%d", expLead);
        size_t ebLen = strlen(eb);
        memcpy(out + o, eb, ebLen);
        o += ebLen;
        out[o] = '\0';
        return m_ptr_value(m_string_new(out, (uint32_t)o));
    }
    char exact[160];
    snprintf(exact, sizeof exact, "%.100e", mag);
    char* eAt = strchr(exact, 'e');
    int expLead = (int)strtol(eAt + 1, NULL, 10);
    int cut = digits + 1;
    char dig[128];
    int carry = 0;
    render_sig_digits(exact, cut, &carry, dig);
    if (carry) {
        expLead++;
        memset(dig, '0', (size_t)cut);
        dig[0] = '1';
    }
    if (neg) out[o++] = '-';
    out[o++] = dig[0];
    if (digits != 0) {
        out[o++] = '.';
        for (int j = 1; j < cut; j++) out[o++] = dig[j];
    }
    out[o++] = 'e';
    if (expLead >= 0) { out[o++] = '+'; }
    else { out[o++] = '-'; expLead = -expLead; }
    char eb[16];
    snprintf(eb, sizeof eb, "%d", expLead);
    size_t ebLen = strlen(eb);
    memcpy(out + o, eb, ebLen);
    o += ebLen;
    out[o] = '\0';
    return m_ptr_value(m_string_new(out, (uint32_t)o));
}

static MValue native_number_toPrecision(VM* vm, MValue thisv,
                                        MValue* args, uint32_t argc) {
    /* spec order: ThisNumberValue → (precision undefined → ToString) →
     * ToIntegerOrInfinity (observable ToNumber) → non-finite early
     * return → the precisionCount validity + range checks */
    double d = m_this_number_value(vm, thisv, "toPrecision");
    double t = 0;
    if (argc > 0 && args[0] != M_UNDEFINED) {
        double dr = m_to_number_value(vm, args[0]);
        t = isnan(dr) ? 0 : trunc(dr);
    } else {
        /* undefined → ! ToString(number) */
        return m_ptr_value(m_value_string(m_number_value(d)));
    }
    if (isnan(d)) return m_ptr_value(m_string_new("NaN", 3));
    if (isinf(d))
        return m_ptr_value(m_string_new(d > 0 ? "Infinity" : "-Infinity",
                                         d > 0 ? 8 : 9));
    int precision = 0;
    if (isinf(t))
        m_throw_named(vm, "RangeError",
                      "toPrecision() digits argument exceeds the "
                      "maximum of 100");
    if (t < 1 || t > 100)
        m_throw_named(vm, "RangeError",
                      "toPrecision() digits argument must be between "
                      "1 and 100");
    precision = (int)t;
    char out[220];
    size_t o = 0;
    double mag = fabs(d);
    int neg = d < 0;
    if (mag == 0.0) {
        if (neg) out[o++] = '-';
        if (precision == 1) { out[o++] = '0'; out[o] = '\0';
            return m_ptr_value(m_string_new(out, (uint32_t)o)); }
        out[o++] = '0';
        out[o++] = '.';
        for (int i = 0; i < precision - 1; i++) out[o++] = '0';
        out[o] = '\0';
        return m_ptr_value(m_string_new(out, (uint32_t)o));
    }
    char exact[160];
    snprintf(exact, sizeof exact, "%.100e", mag);
    char* eAt = strchr(exact, 'e');
    int expLead = (int)strtol(eAt + 1, NULL, 10);
    int cut = precision;
    char dig[128];
    int carry = 0;
    render_sig_digits(exact, cut, &carry, dig);
    if (carry) {
        expLead++;
        memset(dig, '0', (size_t)cut);
        dig[0] = '1';
    }
    if (expLead < -6 || expLead >= precision) {
        /* exponential layout */
        if (neg) out[o++] = '-';
        out[o++] = dig[0];
        if (precision != 1) {
            out[o++] = '.';
            for (int j = 1; j < cut; j++) out[o++] = dig[j];
        }
        out[o++] = 'e';
        if (expLead >= 0) { out[o++] = '+'; }
        else { out[o++] = '-'; expLead = -expLead; }
        char eb[16];
        snprintf(eb, sizeof eb, "%d", expLead);
        size_t ebLen = strlen(eb);
        memcpy(out + o, eb, ebLen);
        o += ebLen;
        out[o] = '\0';
        return m_ptr_value(m_string_new(out, (uint32_t)o));
    }
    /* fixed layout */
    if (neg) out[o++] = '-';
    if (expLead == precision - 1) {
        /* the integer form — no decimal point */
        for (int j = 0; j < cut; j++) out[o++] = dig[j];
        out[o] = '\0';
        return m_ptr_value(m_string_new(out, (uint32_t)o));
    }
    if (expLead >= 0) {
        for (int j = 0; j <= expLead; j++) out[o++] = dig[j];
        out[o++] = '.';
        for (int j = expLead + 1; j < cut; j++) out[o++] = dig[j];
        out[o] = '\0';
        return m_ptr_value(m_string_new(out, (uint32_t)o));
    }
    out[o++] = '0';
    out[o++] = '.';
    for (int i = 0; i < -expLead - 1; i++) out[o++] = '0';
    for (int j = 0; j < cut; j++) out[o++] = dig[j];
    out[o] = '\0';
    return m_ptr_value(m_string_new(out, (uint32_t)o));
}

/* — Number.prototype.toString(radix) — */

static MValue native_number_toString(VM* vm, MValue thisv, MValue* args,
                                     uint32_t argc) {
    double d = m_this_number_value(vm, thisv, "toString"); /* thisNumberValue: primitives and Number wrappers  */
    int radix = 10;
    if (argc > 0 && args[0] != M_UNDEFINED) {
        /* spec: undefined → 10; ToInteger first (NaN → +0 → 10); the
         * 2–36 range check after truncation (fractional radixes truncate
         * node-style instead of throwing) */
        double r = m_to_number_value(vm, args[0]);
        double t = isnan(r) ? 0 : trunc(r);
        if (t != 0 && (t < 2 || t > 36))
            m_throw_named(vm, "RangeError",
                          "toString() radix must be between 2 and 36");
        if (t != 0) radix = (int)t;
    }
    if (isnan(d)) return m_ptr_value(m_string_new("NaN", 3));
    if (isinf(d))
        return m_ptr_value(m_string_new(d > 0 ? "Infinity" : "-Infinity",
                                         d > 0 ? 8 : 9));
    if (d == 0.0) return m_ptr_value(m_string_new("0", 1)); /* -0 → "0" */
    if (radix == 10)
        /* radix 10 is ToString: the shortest round-trip + the spec's
         * own layout (m_number_string). The hand-rolled loop below
         * printed 30 raw fraction digits — wrong for every fractional
         * value: (0.1).toString() was 0.1000000000000000055…, and a
         * subnormal degenerated to a grid of zeros. Radix ≠ 10 stays
         * on the integer+digit loop (documented approximation). */
        return m_ptr_value(m_number_string(d));
    const char* digits = "0123456789abcdefghijklmnopqrstuvwxyz";
    char out[512];
    int oLen = 0;
    double mag = d < 0 ? -d : d;
    if (d < 0) out[oLen++] = '-';
    uint64_t ip = (uint64_t)floor(mag);
    char tmp[160];
    int tLen = 0;
    if (ip == 0) {
        tmp[tLen++] = '0';
    } else {
        while (ip > 0) {
            tmp[tLen++] = digits[ip % (uint64_t)radix];
            ip /= (uint64_t)radix;
        }
    }
    while (tLen > 0) out[oLen++] = tmp[--tLen];
    double frac = mag - floor(mag);
    if (frac > 0) {
        out[oLen++] = '.';
        for (int i = 0; i < 30 && frac > 0; i++) {
            frac *= radix;
            int digit = (int)floor(frac);
            if (digit >= radix) digit = radix - 1; /* fp fuzz */
            out[oLen++] = digits[digit];
            frac -= digit;
        }
    }
    return m_ptr_value(m_string_new(out, (uint32_t)oLen));
}

/* — process (pid, kill) — */

static MValue native_process_kill(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0)
        m_throw_named(vm, "TypeError", "process.kill requires a pid");
    double pidD = m_to_number_value(vm, args[0]);
    if (isnan(pidD))
        m_throw_named(vm, "TypeError", "process.kill pid must be a number");
    double sigD = argc > 1 ? m_to_number_value(vm, args[1]) : 0.0;
    int rc = kill((pid_t)(int)pidD, (int)sigD);
    if (rc == 0) return M_UNDEFINED;
    const char* code = errno == ESRCH ? "ESRCH"
                     : errno == EPERM ? "EPERM"
                     : errno == EINVAL ? "EINVAL"
                     : "UNKNOWN";
    /* the bundle reads error.code — a plain object carries it */
    MObject* err = m_object_new();
    err->proto = m_object_proto_object(); /*  plain objects chain */
    MString* codeName = m_string_new("code", 4);
    m_object_set(err, m_ptr_value(codeName),
                 m_ptr_value(m_string_new(code, (uint32_t)strlen(code))));
    MString* msgName = m_string_new("message", 7);
    char buf[64];
    snprintf(buf, sizeof buf, "kill %s", code);
    m_object_set(err, m_ptr_value(msgName),
                 m_ptr_value(m_string_new(buf, (uint32_t)strlen(buf))));
    m_throw(vm, m_obj_value(err));
    return M_UNDEFINED;
}

static MValue native_boolean_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* plain call: ToBoolean per spec; [[Construct]]: a Boolean wrapper
     * (spec §19.3.1.1) */
    MValue prim = argc == 0 ? M_FALSE : (m_truthy(args[0]) ? M_TRUE : M_FALSE);
    if (m_vm_native_construct(vm))
        return m_mint_wrapper(vm, thisv, prim,
                              m_vm_kind_proto(vm, "Boolean"));
    return prim;
}
/* Boolean/Number/String.prototype.toLocaleString — node's face is
 * "return this.toString()": the receiver stays primitive (strict
 * native) so a user accessor planted on the kind prototype fires with
 * this = the primitive (the primitive_this_value_getter rows demand
 * the getter sees it) */
static MValue native_boolean_to_locale_string(VM* vm, MValue thisv,
                                              MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    (void)m_this_boolean_value(vm, thisv, "toLocaleString"); /* throws for foreign kinds — receiver kept as-is (box stays box) */
    MValue fn = get_prop_key(vm, thisv,
                             m_ptr_value(m_string_ascii("toString")));
    if (!m_is_fn(fn))
        m_throw_named(vm, "TypeError",
                      "Boolean.prototype.toLocaleString: toString is not a function");
    return m_call_value(vm, fn, thisv, NULL, 0);
}
static MValue native_number_to_locale_string(VM* vm, MValue thisv,
                                             MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    (void)m_this_number_value(vm, thisv, "toLocaleString"); /* throws for foreign kinds — receiver kept as-is */
    MValue fn = get_prop_key(vm, thisv,
                             m_ptr_value(m_string_ascii("toString")));
    if (!m_is_fn(fn))
        m_throw_named(vm, "TypeError",
                      "Number.prototype.toLocaleString: toString is not a function");
    return m_call_value(vm, fn, thisv, NULL, 0);
}
static MValue native_boolean_toString(VM* vm, MValue thisv, MValue* args,
                                      uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    /* thisBooleanValue: primitive boolean or Boolean wrapper answers its
     * [[BooleanData]]; anything else TypeError */
    MValue b = m_this_boolean_value(vm, thisv, "toString");
    return m_ptr_value(m_string_new(b == M_TRUE ? "true" : "false",
                                    b == M_TRUE ? 4 : 5));
}
/* spec Boolean.prototype.valueOf — thisBooleanValue: primitives
 * and Boolean wrappers answer their [[BooleanData]]; anything else TypeError */
static MValue native_boolean_valueOf(VM* vm, MValue thisv, MValue* args,
                                     uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    return m_this_boolean_value(vm, thisv, "valueOf");
}

static const MNativeEntry kBooleanMethodNatives[] = {
    {"toString", native_boolean_toString},
    {"toLocaleString", native_boolean_to_locale_string},
    {"valueOf", native_boolean_valueOf},
};

static const MNativeEntry kStringCtorNatives[] = {
    {"String", native_string_ctor},
};
static const MNativeEntry kBooleanCtorNatives[] = {
    {"Boolean", native_boolean_ctor},
};
static MValue native_number_is_finite(VM* vm, MValue thisv,
                                      MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc == 0) return M_FALSE;
    if (!m_is_number(args[0])) return M_FALSE; /* no coercion, per spec */
    double d = m_as_double(args[0]);
    return (!isnan(d) && !isinf(d)) ? M_TRUE : M_FALSE;
}

/* — the internal Function stratum. None of these is exposed
 * under any global binding: %Function% (the eval family) stays refused,
 * so no `Function` name ever exists; only [[Prototype]] faces and
 * intrinsic-identity links ride these natives. */
static MValue native_stratum_fpproto_call(VM* vm, MValue thisv,
                                          MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    return M_UNDEFINED; /* spec: %Function.prototype% called returns undefined */
}
static MValue native_stratum_fn_refused(VM* vm, MValue thisv,
                                        MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    m_throw_named(vm, "TypeError",
                  "Function is not in the Mikro profile (the eval family "
                  "is refused)");
}
/* — the zero-argument CreateDynamicFunction case:
 * `%GeneratorFunction%` / `%AsyncGeneratorFunction%` / `%AsyncFunction%`
 * with no arguments spec-compile an empty body — no source is ever
 * evaluated, so the eval-family refusal does not apply.
 * Any argument keeps the loud refusal. Fresh empty-body closure per
 * call (name "anonymous", length 0), real generator/async code. */
static MValue native_family_gen_ctor(VM* vm, MValue thisv,
                                     MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0) return m_family_mint(vm, 0);
    return native_stratum_fn_refused(vm, thisv, args, argc);
}
static MValue native_family_async_fn_ctor(VM* vm, MValue thisv,
                                          MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0) return m_family_mint(vm, 2);
    return native_stratum_fn_refused(vm, thisv, args, argc);
}
static MValue native_family_async_gen_ctor(VM* vm, MValue thisv,
                                           MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0) return m_family_mint(vm, 1);
    return native_stratum_fn_refused(vm, thisv, args, argc);
}
static MValue native_stratum_thrower(VM* vm, MValue thisv,
                                     MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    m_throw_named(vm, "TypeError",
                  "'caller', 'callee', and 'arguments' properties may not "
                  "be accessed on strict mode functions or the arguments "
                  "objects for calls to them");
}
static const MNativeEntry kFnStratumNatives[] = {
    {"", native_stratum_fpproto_call},
    {"Function", native_stratum_fn_refused},
    {"Function.prototype.restricted", native_stratum_thrower},
    {"GeneratorFunction", native_family_gen_ctor},
    {"AsyncFunction", native_family_async_fn_ctor},
    {"AsyncGeneratorFunction", native_family_async_gen_ctor},
};
/* Function.prototype.bind — bound fns are trampolines carrying their
 * bound this/args on the MFn (see bound_unwrap in vm.c) */
static MValue native_fn_bind(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_fn(thisv))
        m_throw_named(vm, "TypeError", "Bind must be called on a function");
    return m_fn_bind(vm, thisv, args, argc);
}

/* Function.prototype.call/apply — the receiver (thisv) is the target
 * function; per spec the call re-binds `this` to the first argument */
static MValue native_fn_call(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_fn(thisv))
        m_throw_named(vm, "TypeError",
                      "Function.prototype.call was called on a non-function");
    MValue newThis = argc >= 1 ? args[0] : M_UNDEFINED;
    return m_call_value(vm, thisv, newThis, args + 1, argc ? argc - 1 : 0);
}
static MValue native_fn_apply(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_fn(thisv))
        m_throw_named(vm, "TypeError",
                      "Function.prototype.apply was called on a non-function");
    MValue newThis = argc >= 1 ? args[0] : M_UNDEFINED;
    MValue arrV = argc >= 2 ? args[1] : M_UNDEFINED;
    if (arrV == M_UNDEFINED || arrV == M_NULL)
        return m_call_value(vm, thisv, newThis, NULL, 0);
    if (m_is_arr(arrV)) {
        MArray* a = m_as_arr(arrV);
        return m_call_value(vm, thisv, newThis, a->items, a->len);
    }
    /* spec CreateListFromArrayLike validates Object-coercibility — a
     * primitive (string, number, boolean, bigint, symbol) is a
     * non-object and throws; any Object rides the array-like walk */
    if (!spec_is_object(arrV))
        m_throw_named(vm, "TypeError",
                      "CreateListFromArrayLike called on non-object");
    MArray* a = m_create_list_from_array_like(vm, arrV);
    return m_call_value(vm, thisv, newThis, a->items, a->len);
}
static const MNativeEntry kFnBaseNatives[] = {
    {"bind", native_fn_bind},
    {"call", native_fn_call},
    {"apply", native_fn_apply},
};
static MValue native_number_is_nan(VM* vm, MValue thisv,
                                   MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc == 0) return M_FALSE;
    if (!m_is_number(args[0])) return M_FALSE; /* no coercion, per spec */
    return isnan(m_as_double(args[0])) ? M_TRUE : M_FALSE;
}
static MValue native_global_is_nan(VM* vm, MValue thisv,
                                   MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc == 0) return M_TRUE; /* isNaN(undefined) === true */
    return isnan(m_to_number_value(vm, args[0])) ? M_TRUE : M_FALSE;
}
static const MNativeEntry kIsnanNatives[] = {
    {"isNaN", native_global_is_nan},
};

static MValue native_number_is_integer(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc == 0 || !m_is_number(args[0])) return M_FALSE;
    double d = m_as_double(args[0]);
    return isfinite(d) && d == trunc(d) ? M_TRUE : M_FALSE;
}
static MValue native_number_is_safe_integer(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc == 0 || !m_is_number(args[0])) return M_FALSE;
    double d = m_as_double(args[0]);
    if (isnan(d) || isinf(d) || d != trunc(d)) return M_FALSE;
    return d >= -9007199254740991.0 && d <= 9007199254740991.0
               ? M_TRUE
               : M_FALSE;
}
static const MNativeEntry kNumberStaticsNatives[] = {
    {"isFinite", native_number_is_finite},
    {"isNaN", native_number_is_nan},
    {"parseInt", native_parseInt},
    {"parseFloat", native_parseFloat},
    {"isInteger", native_number_is_integer},
    {"isSafeInteger", native_number_is_safe_integer},
};

/* global isFinite: ToNumber then the finite test (spec coercion) */
static MValue native_global_is_finite(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    double d = argc > 0 ? m_to_number_value(vm, args[0]) : NAN;
    return isfinite(d) ? M_TRUE : M_FALSE;
}
static const MNativeEntry kIsFiniteNatives[] = {
    {"isFinite", native_global_is_finite},
};

static const MNativeEntry kNumberCtorNatives[] = {
    {"Number", native_number_ctor},
};
static const MNativeEntry kNumberMethodNatives[] = {
    {"toString", native_number_toString},
    {"toLocaleString", native_number_to_locale_string},
    {"toFixed", native_number_toFixed},
    {"valueOf", native_number_value_of},
    /* the Appendix/es Number method pair — planted at the
     * table tail (registry append keeps earlier indices stable) */
    {"toExponential", native_number_toExponential},
    {"toPrecision", native_number_toPrecision},
};
static MValue native_process_exit(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    (void)vm; (void)thisv;
    double d = argc >= 1 ? m_to_number_value(vm, args[0]) : 0.0;
    if (isnan(d)) d = 0.0;
    exit((int)d);
}

/* the process.nextTick native lives with the queue
 * machinery in object.c — extern here so the process table names it */
extern MValue native_process_next_tick(VM* vm, MValue thisv, MValue* args,
                                       uint32_t argc);

/* — process.memoryUsage — {rss,
 * heapUsed, heapTotal, external}, node-shaped. rss comes from the OS
 * oracle — /proc/self/statm on Linux, MACH_TASK_BASIC_INFO on Darwin —
 * not from an estimate; the heap figures are managed bytes from our
 * GC (allocation-triggered, no generational spaces: heapUsed and
 * heapTotal are the same number by construction — every managed byte
 * is live or awaiting sweep); external counts the ArrayBuffer
 * payload bytes (allocated outside the managed heap). */
static size_t rss_bytes(void) {
#if defined(__APPLE__)
    mach_task_basic_info_data_t info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  (task_info_t)&info, &count) == KERN_SUCCESS)
        return (size_t)info.resident_size;
    return 0;
#elif defined(__linux__)
    FILE* f = fopen("/proc/self/statm", "r");
    if (!f) return 0;
    unsigned long total = 0, resident = 0;
    int got = fscanf(f, "%lu %lu", &total, &resident);
    fclose(f);
    if (got != 2) return 0;
    long ps = sysconf(_SC_PAGESIZE);
    return ps > 0 ? (size_t)resident * (size_t)ps : 0;
#else
    return 0; /* unknown OS — report 0 */
#endif
}

static MValue native_process_cwd(VM* vm, MValue thisv, MValue* args,
                                 uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    char buf[4096];
    if (getcwd(buf, sizeof buf) == NULL)
        m_throw_named(vm, "Error", "getcwd failed");
    return m_ptr_value(m_string_new(buf, (uint32_t)strlen(buf)));
}

/* — process.chdir: the pair of cwd(); a loud SystemError-style failure
 * with the errno name, like node — */
static MValue native_process_chdir(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc < 1 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "path must be a string");
    char* p = m_str_utf8dup((MString*)m_as_ptr(args[0]));
    int rc = chdir(p);
    int err = errno;
    if (rc != 0) {
        /* format, then free — m_throw_named never returns */
        char buf[512];
        snprintf(buf, sizeof buf, "process.chdir('%s') failed (%d)", p, err);
        free(p);
        m_throw_named(vm, "SystemError", "%s", buf);
    }
    free(p);
    return M_UNDEFINED;
}

/* — process.uptime: seconds of process life, honestly (the host boot
 * monotonic floor planted by the process patch) — */
static MValue native_process_uptime(VM* vm, MValue thisv, MValue* args,
                                    uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    if (perf_origin_ms >= 0.0)
        return m_number_value((perf_mono_ms() - perf_origin_ms) / 1000.0);
    return m_number_value(0.0); /* patch order fallback */
}

/* — process.hrtime([prev]): [seconds, nanoseconds]; with a prev reading
 * returns the delta — node's tuple law exactly — */
static MValue native_process_hrtime(VM* vm, MValue thisv, MValue* args,
                                    uint32_t argc) {
    (void)vm; (void)thisv;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t sec = (int64_t)ts.tv_sec, nsec = (int64_t)ts.tv_nsec;
    if (argc >= 1 && m_is_arr(args[0])) {
        MArray* prev = m_as_arr(args[0]);
        double psec = prev->len > 0 ? m_to_number_value(vm, prev->items[0]) : 0;
        double pns = prev->len > 1 ? m_to_number_value(vm, prev->items[1]) : 0;
        int64_t dsec = sec - (int64_t)psec;
        int64_t dn = nsec - (int64_t)pns;
        if (dn < 0) { dn += 1000000000LL; dsec -= 1; }
        MArray* a = m_array_new();
        m_array_resize(a, 2);
        a->items[0] = m_number_value((double)dsec);
        a->items[1] = m_number_value((double)dn);
        return m_arr_value(a);
    }
    MArray* a = m_array_new();
    m_array_resize(a, 2);
    a->items[0] = m_number_value((double)sec);
    a->items[1] = m_number_value((double)nsec);
    return m_arr_value(a);
}

/* — process.umask([mask]): no arg → returns the current mask unchanged;
 * with a number → sets it and returns the previous (node's law). The
 * mask must be ≤ 0777; anything else is a TypeError — */
static MValue native_process_umask(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    (void)vm; (void)thisv;
    mode_t cur = umask(0);
    umask(cur); /* restore — read without changing */
    if (argc >= 1 && m_is_number(args[0])) {
        double d = m_as_double(args[0]);
        long mask = (long)llround(d);
        if (d < 0 || mask > 0777 || d != (double)mask)
            m_throw_named(vm, "TypeError",
                          "mask must be an integer between 0 and 0o777");
        mode_t prev = umask((mode_t)mask);
        return m_number_value((double)prev);
    }
    return m_number_value((double)cur);
}

static MValue native_process_memory_usage(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    /* Snapshot the figures before minting keys/result objects: minting
     * allocates, and allocations move the very numbers being reported */
    size_t rss = rss_bytes();
    size_t heapTotal = gc_heap_allocated();
    size_t heapUsed = gc_heap_used();
    size_t external = m_external_bytes();
    size_t arrayBuffers = m_arraybuffer_external_bytes();
    MObject* o = m_object_new();
    o->proto = m_object_proto_object(); /*  plain objects chain */
    m_object_set(o, m_ptr_value(m_string_new("rss", 3)),
                 m_number_value((double)rss));
    m_object_set(o, m_ptr_value(m_string_new("heapTotal", 9)),
                 m_number_value((double)heapTotal));
    m_object_set(o, m_ptr_value(m_string_new("heapUsed", 8)),
                 m_number_value((double)heapUsed));
    m_object_set(o, m_ptr_value(m_string_new("external", 8)),
                 m_number_value((double)external));
    m_object_set(o, m_ptr_value(m_string_new("arrayBuffers", 12)),
                 m_number_value((double)arrayBuffers));
    return m_obj_value(o);
}

/* — process.spawnSelf — mikro re-execs itself, under hard limits, when the
 * operator opts in (MIKRO_ALLOW_REEXEC=1).
 *
 * Why this exists: MolnOS Functions run untrusted(ish) tenant code in a
 * per-invocation process. The whole tier is meaningless without a fork —
 * and mikro's one deliberate refusal is fork. This is the single,
 * narrow exception, and it is exactly as big as MolnOS needs and nothing
 * more:
 *   - it re-execs THE SAME BINARY (execv of the resolved own path), never
 *     an arbitrary program, never a shell, never argv from the child's
 *     schema beyond the one script argument;
 *   - the operator must set MIKRO_ALLOW_REEXEC=1 in the environment or
 *     the call refuses with ERR_MIKRO_UNSUPPORTED (same loud refusal
 *     shape as every other unsupported face);
 *   - pre-exec failures exit with a distinguishable code so the supervisor
 *     can say WHICH step refused, not just that the process died:
 *     121 = setpgid failed (process group), 122 = RLIMIT_AS could not be
 *     applied (non-EINVAL), 123 = RLIMIT_CPU could not be applied
 *     (non-EINVAL), 124 = RLIMIT_NOFILE could not be applied, 125 = chdir
 *     failed, 127 = exec failed. Anything else is a bug, not a limit;
 *   - the child runs with RLIMIT_AS (when the OS enforces it),
 *     RLIMIT_CPU, RLIMIT_NOFILE, own process group, stdio detached to
 *     /dev/null (unless MOLNOS_DEBUG_CHILD=1) and an env passed
 *     explicitly by the caller (or the parent's, when omitted);
 *   - the parent waits with wait4 and reports rusage as one object —
 *     the same contract molnos-run (the MolnOS C supervisor) prints.
 *   - a wall-clock deadline is mandatory (default 10 s); on expiry the
 *     whole process group is SIGKILLed.
 *
 * The child is mikro running a different script with the same profile —
 * no eval, no new modules, no new escapes. It is "a separate mikro
 * process, started by mikro, under limits", which is mikro's documented
 * model; this is simply the one place it is reachable from inside.
 *
 * Returns a Promise<SpawnResult>:
 *   { exitCode: number|null, signal: number|null, timedOut: boolean,
 *     wallMs: number, maxRssKb: number, userCpuMs: number, sysCpuMs: number,
 *     memoryLimitEnforced: boolean|null }
 * exitCode is null iff the child died by signal (signal is the signo,
 * matching molnos-run). memoryLimitEnforced: false on platforms whose
 * RLIMIT_AS is unsupported (Darwin/EINVAL), true elsewhere when a memory
 * cap was requested, null when the caller opted out (memoryMb: 0). */

#define SPAWN_SELF_WALL_DEFAULT_MS 10000
#define SPAWN_SELF_MEM_DEFAULT_MB 256
#define SPAWN_SELF_CPU_DEFAULT_SEC 10
#define SPAWN_SELF_NOFILE_DEFAULT 64
#define SPAWN_SELF_POLL_MS 5

typedef struct MSpawnSelf {
    struct MSpawnSelf* next; /* outstanding-jobs list; GC roots walk it */
    pid_t pid;
    void* promise;           /* MPromise* — rooted while outstanding */
    int64_t startMs;
    int64_t deadlineMs;
    int memoryLimited;       /* 1 applied, 0 unsupported(EINVAL), -1 skipped */
    int timedOut;
} MSpawnSelf;

static MSpawnSelf* sSpawnSelfOutstanding = NULL;

static int64_t spawnself_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;
}


static void spawnself_unlink(MSpawnSelf* st) {
    MSpawnSelf** pp = &sSpawnSelfOutstanding;
    while (*pp) {
        if (*pp == st) { *pp = st->next; return; }
        pp = &(*pp)->next;
    }
}

static void spawnself_poll(VM* vm, void* ud) {
    MSpawnSelf* st = (MSpawnSelf*)ud;
    int status = 0;
    struct rusage usage;
    memset(&usage, 0, sizeof(usage));
    pid_t r = wait4(st->pid, &status, WNOHANG, &usage);
    if (r == 0) {
        if (spawnself_now_ms() >= st->deadlineMs) {
            st->timedOut = 1;
            kill(-st->pid, SIGKILL);
            kill(st->pid, SIGKILL);
        }
        m_ctimer_add(SPAWN_SELF_POLL_MS, spawnself_poll, st);
        return;
    }
    if (r < 0 && errno == EINTR) {
        m_ctimer_add(SPAWN_SELF_POLL_MS, spawnself_poll, st);
        return;
    }
    /* Reaped (r == pid) or ECHILD (shouldn't happen — we own the pid).
     * Build the result object and settle the promise. */
    int64_t wall = spawnself_now_ms() - st->startMs;
    int64_t user_ms = (int64_t)usage.ru_utime.tv_sec * 1000 + (usage.ru_utime.tv_usec / 1000);
    int64_t sys_ms  = (int64_t)usage.ru_stime.tv_sec * 1000 + (usage.ru_stime.tv_usec / 1000);
#if defined(__APPLE__)
    int64_t max_rss_kb = (int64_t)(usage.ru_maxrss / 1024); /* bytes -> KB */
#else
    int64_t max_rss_kb = (int64_t)usage.ru_maxrss;          /* already KB */
#endif
    MObject* o = m_object_new();
    o->proto = m_object_proto_object();
    if (r == st->pid && WIFEXITED(status)) {
        m_object_set(o, m_ptr_value(m_string_new("exitCode", 8)),
                     m_number_value((double)WEXITSTATUS(status)));
        m_object_set(o, m_ptr_value(m_string_new("signal", 6)), M_NULL);
    } else if (r == st->pid && WIFSIGNALED(status)) {
        m_object_set(o, m_ptr_value(m_string_new("exitCode", 8)), M_NULL);
        m_object_set(o, m_ptr_value(m_string_new("signal", 6)),
                     m_number_value((double)WTERMSIG(status)));
    } else { /* ECHILD — unrecoverable accounting; say so, don't invent */
        m_object_set(o, m_ptr_value(m_string_new("exitCode", 8)), M_NULL);
        m_object_set(o, m_ptr_value(m_string_new("signal", 6)), M_NULL);
    }
    m_object_set(o, m_ptr_value(m_string_new("timedOut", 8)),
                 st->timedOut ? M_TRUE : M_FALSE);
    m_object_set(o, m_ptr_value(m_string_new("wallMs", 6)),
                 m_number_value((double)wall));
    m_object_set(o, m_ptr_value(m_string_new("maxRssKb", 8)),
                 m_number_value((double)max_rss_kb));
    m_object_set(o, m_ptr_value(m_string_new("userCpuMs", 9)),
                 m_number_value((double)user_ms));
    m_object_set(o, m_ptr_value(m_string_new("sysCpuMs", 8)),
                 m_number_value((double)sys_ms));
    m_object_set(o, m_ptr_value(m_string_new("memoryLimitEnforced", 19)),
                 st->memoryLimited < 0 ? M_NULL : (st->memoryLimited ? M_TRUE : M_FALSE));
    spawnself_unlink(st);
    m_promise_settle(vm, (MPromise*)st->promise, 1, m_obj_value(o));
    free(st);
}

static void roots_spawnself(void) {
    for (MSpawnSelf* st = sSpawnSelfOutstanding; st; st = st->next)
        if (st->promise) gc_mark_any(st->promise);
}

void host_gc_boot(void) { gc_add_roots(roots_spawnself); }

/* read an optional non-negative integer option; range-checked */
static int spawnself_opt_int(VM* vm, MObject* opts, const char* key,
                             uint32_t keylen, int64_t dflt,
                             int64_t lo, int64_t hi, int64_t* out) {
    *out = dflt;
    if (!opts) return 0;
    MValue v = m_object_get(opts, m_ptr_value(m_string_new(key, keylen)));
    if (!m_is_number(v)) {
        if (v != M_UNDEFINED) {
            m_throw_named(vm, "TypeError", "spawnSelf: option '%s' must be a number", key);
            return -1;
        }
        return 0;
    }
    int64_t n = (int64_t)llround(m_as_double(v));
    if (n < lo || n > hi) {
        m_throw_named(vm, "RangeError", "spawnSelf: option '%s' out of range (%lld..%lld)",
                      key, (long long)lo, (long long)hi);
        return -1;
    }
    *out = n;
    return 0;
}

/* build the child argv/envp; the script path is the only argument */
static MValue native_process_spawn_self(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    const char* allow = getenv("MIKRO_ALLOW_REEXEC");
    if (!allow || strcmp(allow, "1") != 0) {
        m_throw_named(vm, "Error",
                      "ERR_MIKRO_UNSUPPORTED: process.spawnSelf requires MIKRO_ALLOW_REEXEC=1 "
                      "(operator opt-in)");
        return M_UNDEFINED; /* unreachable */
    }
    if (argc < 1 || !m_is_string(args[0])) {
        m_throw_named(vm, "TypeError", "spawnSelf expects a script path (string)");
        return M_UNDEFINED; /* unreachable */
    }
    char* script = m_str_utf8dup((MString*)m_as_ptr(args[0]));
    size_t script_len = strlen(script);
    if (script_len == 0 || script_len >= 4096) {
        free(script);
        m_throw_named(vm, "RangeError", "spawnSelf: script path must be 1..4095 bytes");
        return M_UNDEFINED; /* unreachable */
    }
    for (size_t i = 0; i < script_len; i++) {
        if (script[i] == '\0') { /* paranoia: embedded NUL smuggles a tail */
            free(script);
            m_throw_named(vm, "RangeError", "spawnSelf: embedded NUL in script path");
            return M_UNDEFINED; /* unreachable */
        }
    }

    MObject* opts = (argc >= 2 && m_is_obj(args[1])) ? m_as_obj(args[1]) : NULL;
    int64_t memoryMb, cpuSec, wallMs, nofile;
    if (spawnself_opt_int(vm, opts, "memoryMb", 8, SPAWN_SELF_MEM_DEFAULT_MB, 0, 65536, &memoryMb) < 0 ||
        spawnself_opt_int(vm, opts, "cpuSec",   6, SPAWN_SELF_CPU_DEFAULT_SEC, 0, 86400, &cpuSec)   < 0 ||
        spawnself_opt_int(vm, opts, "wallMs",   6, SPAWN_SELF_WALL_DEFAULT_MS, 1, 3600000, &wallMs) < 0 ||
        spawnself_opt_int(vm, opts, "nofile",   6, SPAWN_SELF_NOFILE_DEFAULT, 0, 65536, &nofile)     < 0) {
        free(script);
        return M_UNDEFINED; /* unreachable */
    }

    char* cwd = NULL;
    if (opts) {
        MValue cv = m_object_get(opts, m_ptr_value(m_string_new("cwd", 3)));
        if (m_is_string(cv)) cwd = m_str_utf8dup((MString*)m_as_ptr(cv));
        else if (cv != M_UNDEFINED) {
            free(script);
            m_throw_named(vm, "TypeError", "spawnSelf: option 'cwd' must be a string");
            return M_UNDEFINED; /* unreachable */
        }
    }

    /* env: array of "KEY=VALUE" strings; omitted -> inherit */
    char* envItems[256];
    uint32_t envCount = 0;
    int envInherit = 1;
    if (opts) {
        MValue ev = m_object_get(opts, m_ptr_value(m_string_new("env", 3)));
        if (m_is_arr(ev)) {
            envInherit = 0;
            MArray* a = m_as_arr(ev);
            if (a->len > 255) {
                free(script); free(cwd);
                m_throw_named(vm, "RangeError", "spawnSelf: env exceeds 255 entries");
                return M_UNDEFINED; /* unreachable */
            }
            size_t totalBytes = 0;
            for (uint32_t i = 0; i < a->len; i++) {
                MValue item = a->items[i];
                if (!m_is_string(item)) {
                    for (uint32_t j = 0; j < i; j++) free(envItems[j]);
                    free(script); free(cwd);
                    m_throw_named(vm, "TypeError", "spawnSelf: env entries must be strings");
                    return M_UNDEFINED; /* unreachable */
                }
                char* itemDup = m_str_utf8dup((MString*)m_as_ptr(item));
                size_t il = strlen(itemDup);
                char* eq = strchr(itemDup, '=');
                if (!eq || eq == itemDup) {
                    free(itemDup);
                    for (uint32_t j = 0; j < i; j++) free(envItems[j]);
                    free(script); free(cwd);
                    m_throw_named(vm, "RangeError",
                                  "spawnSelf: env entry must be 'KEY=VALUE' with a non-empty key");
                    return M_UNDEFINED; /* unreachable */
                }
                totalBytes += il + 1;
                if (totalBytes > 32768) {
                    free(itemDup);
                    for (uint32_t j = 0; j < i; j++) free(envItems[j]);
                    free(script); free(cwd);
                    m_throw_named(vm, "RangeError", "spawnSelf: env exceeds 32768 bytes");
                    return M_UNDEFINED; /* unreachable */
                }
                envItems[envCount++] = itemDup;
            }
        } else if (ev != M_UNDEFINED) {
            free(script); free(cwd);
            m_throw_named(vm, "TypeError", "spawnSelf: option 'env' must be an array of 'KEY=VALUE' strings");
            return M_UNDEFINED; /* unreachable */
        }
    }

    char self[PATH_MAX];
    if (host_self_path(self, sizeof(self)) != 0) {
        free(script); free(cwd);
        for (uint32_t i = 0; i < envCount; i++) free(envItems[i]);
        m_throw_named(vm, "Error", "ERR_MIKRO_UNSUPPORTED: could not resolve the own executable path");
        return M_UNDEFINED; /* unreachable */
    }

    MPromise* promise = m_promise_new();
    MSpawnSelf* st = (MSpawnSelf*)malloc(sizeof(*st));
    if (!st) {
        free(script); free(cwd);
        for (uint32_t i = 0; i < envCount; i++) free(envItems[i]);
        m_throw_named(vm, "Error", "spawnSelf: out of memory");
        return M_UNDEFINED; /* unreachable */
    }
    st->next = NULL;
    st->pid = 0;
    st->promise = promise;
    st->startMs = spawnself_now_ms();
    st->deadlineMs = st->startMs + wallMs;
#if defined(__APPLE__)
    /* Darwin does not enforce RLIMIT_AS (EINVAL) — report honestly */
    st->memoryLimited = memoryMb > 0 ? 0 : -1;
#else
    st->memoryLimited = memoryMb > 0 ? 1 : -1;
#endif
    st->timedOut = 0;

    pid_t pid = fork();
    if (pid < 0) {
        free(st);
        free(script); free(cwd);
        for (uint32_t i = 0; i < envCount; i++) free(envItems[i]);
        m_throw_named(vm, "Error", "spawnSelf: fork failed (errno=%d)", errno);
        return M_UNDEFINED; /* unreachable */
    }

    if (pid == 0) {
        /* Child: own process group (so the parent can kill the tree),
         * hard limits, cwd, stdio to /dev/null, exec self. */
        /* the parent also setpgid()s us (pid == pid); losing that race
         * shows up as a transient EPERM on macOS (~1/2000 spawns,
         * measured live). EPERM is benign only if the group change we
         * wanted already holds (we are our own group leader); any
         * other failure — or EPERM without that end state — is
         * fatal: without our own process group the parent's
         * kill(-pid) tree-kill invariant is broken */
        if (setpgid(0, 0) != 0) {
            if (errno == EPERM && getpgrp() == getpid()) {
                /* benign race loss: the parent won, group already set */
            } else {
                if (getenv("MOLNOS_DEBUG_CHILD") != NULL)
                    fprintf(stderr, "mikro: spawnSelf: setpgid: %s (errno %d, pgrp %d, pid %d)\n",
                            strerror(errno), errno, (int)getpgrp(), (int)getpid());
                _exit(121);
            }
        }
        if (memoryMb > 0) {
            struct rlimit as_lim;
            as_lim.rlim_cur = as_lim.rlim_max = (rlim_t)memoryMb * 1024ULL * 1024ULL;
            if (setrlimit(RLIMIT_AS, &as_lim) != 0 && errno != EINVAL) {
                if (getenv("MOLNOS_DEBUG_CHILD") != NULL)
                    fprintf(stderr, "mikro: spawnSelf: setrlimit(RLIMIT_AS): %s (errno %d)\n", strerror(errno), errno);
                _exit(122);
            }
        }
        if (cpuSec > 0) {
            struct rlimit cpu_lim;
            cpu_lim.rlim_cur = cpu_lim.rlim_max = (rlim_t)cpuSec;
            if (setrlimit(RLIMIT_CPU, &cpu_lim) != 0 && errno != EINVAL) {
                if (getenv("MOLNOS_DEBUG_CHILD") != NULL)
                    fprintf(stderr, "mikro: spawnSelf: setrlimit(RLIMIT_CPU): %s (errno %d)\n", strerror(errno), errno);
                _exit(123);
            }
        }
        if (nofile > 0) {
            struct rlimit nf_lim;
            nf_lim.rlim_cur = nf_lim.rlim_max = (rlim_t)nofile;
            if (setrlimit(RLIMIT_NOFILE, &nf_lim) != 0 && errno != EINVAL) {
                if (getenv("MOLNOS_DEBUG_CHILD") != NULL)
                    fprintf(stderr, "mikro: spawnSelf: setrlimit(RLIMIT_NOFILE): %s (errno %d)\n", strerror(errno), errno);
                _exit(124);
            }
        }
        if (cwd && chdir(cwd) != 0) {
            if (getenv("MOLNOS_DEBUG_CHILD") != NULL)
                fprintf(stderr, "mikro: spawnSelf: chdir(%s): %s (errno %d)\n", cwd, strerror(errno), errno);
            _exit(125);
        }
        if (getenv("MOLNOS_DEBUG_CHILD") == NULL) {
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) {
                dup2(dn, 0);
                dup2(dn, 1);
                dup2(dn, 2);
                if (dn > 2) close(dn);
            }
        }
        for (int fd = 3; fd < 1024; fd++) close(fd);
        if (envInherit) {
            extern char** environ;
            char* const childArgv[] = { self, script, NULL };
            execve(self, childArgv, environ);
        } else {
            char* childEnvp[256 + 1];
            for (uint32_t i = 0; i < envCount; i++) childEnvp[i] = envItems[i];
            childEnvp[envCount] = NULL;
            char* const childArgv[] = { self, script, NULL };
            execve(self, childArgv, childEnvp);
        }
        _exit(127); /* exec failed */
    }

    /* Parent */
    setpgid(pid, pid);
    st->pid = pid;
    st->next = sSpawnSelfOutstanding;
    sSpawnSelfOutstanding = st;
    free(script);
    free(cwd);
    for (uint32_t i = 0; i < envCount; i++) free(envItems[i]);

    if (m_ctimer_add(SPAWN_SELF_POLL_MS, spawnself_poll, st) < 0) {
        spawnself_unlink(st);
        kill(-st->pid, SIGKILL);
        kill(st->pid, SIGKILL);
        free(st);
        m_throw_named(vm, "Error", "spawnSelf: could not arm the wait timer");
        return M_UNDEFINED; /* unreachable */
    }
    return m_promise_value(promise);
}

static const MNativeEntry kProcessNatives[] = {
    {"kill", native_process_kill},
    {"exit", native_process_exit},
    {"nextTick", native_process_next_tick},
    {"memoryUsage", native_process_memory_usage},
    {"cwd", native_process_cwd},
    {"chdir", native_process_chdir},
    {"uptime", native_process_uptime},
    {"hrtime", native_process_hrtime},
    {"umask", native_process_umask},
    {"spawnSelf", native_process_spawn_self},
};
/* — the merged registry router — */

static const MNativeEntry kEmptyNatives[] = {
    {"", NULL}, /* never materialized — count-0 registry segments */
};

/* Function.prototype.toString — the real law (one native; the
 * fn receiver arm in vm.c serves it, node's exact bytes) */
static const MNativeEntry kFnToStringNatives[] = {
    {"toString", native_fn_toString},
};

const MNativeEntry* m_registry_table(MRegId id, uint32_t* count) {
    switch (id) {
        case MREG_CONSOLE:
            *count = sizeof kConsoleNatives / sizeof kConsoleNatives[0];
            return kConsoleNatives;
        case MREG_PROCESS_STREAMS:
            *count = sizeof kProcessStreamsNatives / sizeof kProcessStreamsNatives[0];
            return kProcessStreamsNatives;
        case MREG_MODULE_PACKAGE:
            *count = sizeof kModulePackageNatives / sizeof kModulePackageNatives[0];
            return kModulePackageNatives;
        case MREG_MATH:
            *count = sizeof kMathNatives / sizeof kMathNatives[0];
            return kMathNatives;
        case MREG_JSON:
            *count = sizeof kJsonNatives / sizeof kJsonNatives[0];
            return kJsonNatives;
        case MREG_OBJECT_CTOR: return m_object_ctor_natives(count);
        case MREG_ARGUMENTS_GUARD: return m_arguments_guard_natives(count);
        case MREG_OBJECT: return m_object_statics(count);
        case MREG_ARRAY_STATIC: return m_array_statics(count);
        case MREG_MAP_STATIC: return m_map_statics(count);
        case MREG_SET_CTOR: return m_set_ctor(count);
        case MREG_SET_METHODS: return m_set_methods(count);
        case MREG_ITERATOR: return m_iterator_ctor_natives(count);
        case MREG_ITERATOR_STATICS: return m_iterator_statics_natives(count);
        case MREG_ITERATOR_METHODS: return m_iterator_methods_natives(count);
        case MREG_ITER_HELPER_METHODS: return m_iter_helper_methods_natives(count);
        case MREG_WRAP_ITER_METHODS: return m_wrap_iter_methods_natives(count);
        case MREG_UINT8_STATICS: return m_uint8_statics_natives(count);
        case MREG_UINT8_METHODS: return m_uint8_methods_natives(count);
        case MREG_ERROR_STATICS: return m_error_statics_natives(count);
        case MREG_REGEXP_STATICS: return m_regexp_statics_natives(count);
        case MREG_FROMASYNC_INTERNAL: return m_fromasync_internal_natives(count);
        case MREG_MAP_CTOR: return m_map_ctor(count);
        case MREG_MAP_METHODS: return m_map_methods(count);
        case MREG_STRING_CTOR:
            *count = sizeof kStringCtorNatives / sizeof kStringCtorNatives[0];
            return kStringCtorNatives;
        case MREG_BOOLEAN:
            *count = sizeof kBooleanCtorNatives / sizeof kBooleanCtorNatives[0];
            return kBooleanCtorNatives;
        case MREG_BOOLEAN_METHODS:
            *count = sizeof kBooleanMethodNatives / sizeof kBooleanMethodNatives[0];
            return kBooleanMethodNatives;
        case MREG_NUMBER_CTOR:
            *count = sizeof kNumberCtorNatives / sizeof kNumberCtorNatives[0];
            return kNumberCtorNatives;
        case MREG_REGEXP_CTOR: return m_regexp_ctor_natives(count);
        case MREG_REGEXP_METHODS: return m_regexp_methods_natives(count);
        case MREG_REGEXP_FACE_GETTERS: return m_regexp_face_getter_natives(count);
        case MREG_CONTAINER_SIZE_GETTERS: return m_container_size_getters(count);
        case MREG_OBJECT_DUNDER: return m_object_dunder_getters(count);
        case MREG_PROMISE_SPECIES: return m_promise_species_getters(count);
        case MREG_REGEXP_SYMBOL_METHODS: return m_regexp_symbol_method_natives(count);
        case MREG_SETINTERVAL: return m_set_interval_natives(count);
        case MREG_CLEARINTERVAL: return m_clear_interval_natives(count);
        case MREG_SETIMMEDIATE: return m_set_immediate_natives(count);
        case MREG_CLEARIMMEDIATE: return m_clear_immediate_natives(count);
        case MREG_URL_CTOR: return m_url_ctor_natives(count);
        case MREG_URL_METHODS: return m_url_methods_natives(count);
        case MREG_URLSEARCHPARAMS_CTOR: return m_urlsearchparams_ctor_natives(count);
        case MREG_URLSEARCHPARAMS_METHODS: return m_urlsearchparams_methods_natives(count);
        case MREG_URL_MODULE: return m_url_module_natives(count);
        case MREG_OS_NATIVES: return m_os_natives(count);
        case MREG_ENCODE_URI_C: return m_encode_uri_c_natives(count);
        case MREG_DECODE_URI_C: return m_decode_uri_c_natives(count);
        case MREG_BUFFER_MODULE: return m_buffer_module_natives(count);
        case MREG_EVENTS_CTOR: return m_ee_ctor_natives(count);
        case MREG_EVENTS_METHODS: return m_ee_methods_natives(count);
        case MREG_CIPHER_METHODS: return m_cipher_methods_natives(count);
        case MREG_SERVER_METHODS: return m_server_methods_natives(count);
        case MREG_RES_METHODS: return m_res_methods_natives(count);
        case MREG_REQ_METHODS: return m_req_methods_natives(count);
        case MREG_NET_MODULE: return m_net_module_natives(count);
        case MREG_SOCK_METHODS: return m_sock_methods_natives(count);
        case MREG_HTTP_MODULE: return m_http_module_natives(count);
        case MREG_HTTPS_MODULE: return m_https_module_natives(count);
        case MREG_HTTP2_MODULE: return m_http2_module_natives(count);
        case MREG_TLS_MODULE: return m_tls_module_natives(count);
        case MREG_CHILD_PROCESS: return m_child_process_module_natives(count);
        case MREG_TEXTDECODER_CTOR: return m_textdecoder_ctor_natives(count);
        case MREG_TEXTDECODER_METHODS: return m_textdecoder_methods_natives(count);
        case MREG_TEXTENCODER_CTOR: return m_textencoder_ctor_natives(count);
        case MREG_BTOA: return m_btoa_natives(count);
        case MREG_ATOB: return m_atob_natives(count);
        case MREG_TEXTENCODER_METHODS: return m_textencoder_methods_natives(count);
        case MREG_DOMEXCEPTION_CTOR: return m_domexception_natives(count);
        case MREG_STRUCTURED_CLONE: return m_structured_clone_natives(count);
        case MREG_UTIL: return m_util_natives(count);
        case MREG_ITER_BUILTINS: return m_iter_builtin_natives(count);
        case MREG_GEN_METHODS: return m_gen_method_natives(count);
        case MREG_WREF_CTOR: return m_wref_ctor(count);
        case MREG_WREF_METHODS: return m_wref_methods(count);
        case MREG_FREG_CTOR: return m_freg_ctor(count);
        case MREG_FREG_METHODS: return m_freg_methods(count);
        case MREG_PARSE_INT: *count = sizeof kParseIntNatives / sizeof kParseIntNatives[0];
                             return kParseIntNatives;
        case MREG_PARSE_FLOAT: *count = sizeof kParseFloatNatives / sizeof kParseFloatNatives[0];
                               return kParseFloatNatives;
        case MREG_ISNAN:
            *count = sizeof kIsnanNatives / sizeof kIsnanNatives[0];
            return kIsnanNatives;
        case MREG_ARRAYBUFFER_CTOR: return m_arraybuffer_ctor(count);
        case MREG_ARRAYBUFFER_STATICS: return m_arraybuffer_statics(count);
        case MREG_INT8_CTOR: return m_int8array_ctor(count);
        case MREG_UINT8_CTOR: return m_uint8array_ctor(count);
        case MREG_UINT8CLAMPED_CTOR: return m_uint8clampedarray_ctor(count);
        case MREG_INT16_CTOR: return m_int16array_ctor(count);
        case MREG_UINT16_CTOR: return m_uint16array_ctor(count);
        case MREG_INT32_CTOR: return m_int32array_ctor(count);
        case MREG_UINT32_CTOR: return m_uint32array_ctor(count);
        case MREG_FLOAT32_CTOR: return m_float32array_ctor(count);
        case MREG_FLOAT64_CTOR: return m_float64array_ctor(count);
        case MREG_TYPEDARRAY_SHARED: return m_typedarray_shared(count);
        case MREG_TA_INTRINSIC: return m_ta_intrinsic(count);
        case MREG_TA_GETTERS: return m_ta_getters(count);
        case MREG_TYPEDARRAY_STATICS: return m_typedarray_statics(count);
        case MREG_DATAVIEW_CTOR: return m_dataview_ctor(count);
        case MREG_DATAVIEW_METHODS: return m_dataview_methods(count);
        case MREG_ARRAYBUFFER_METHODS: return m_arraybuffer_methods(count);
        case MREG_FN_TOSTRING:
            *count = sizeof kFnToStringNatives / sizeof kFnToStringNatives[0];
            return kFnToStringNatives;
        case MREG_AB_GETTERS: return m_arraybuffer_getters(count);
        case MREG_DV_GETTERS: return m_dataview_getters(count);
        case MREG_RESPONSE_METHODS: return m_response_methods_natives(count);
        case MREG_BODY_METHODS: return m_body_methods_natives(count);
        case MREG_HEADERS_CTOR: return m_headers_ctor_natives(count);
        case MREG_HEADERS_METHODS: return m_headers_methods_natives(count);
        case MREG_CONTROLLER_CTOR: return m_controller_ctor_natives(count);
        case MREG_SIGNAL_CTOR: return m_signal_ctor_natives(count);
        case MREG_SIGNAL_STATICS: return m_signal_statics_natives(count);
        case MREG_SIGNAL_INTERNAL: return m_signal_internal_natives(count);
        case MREG_PERFORMANCE: return m_performance_natives(count);
        case MREG_STDIN: return m_stdin_natives(count);
        case MREG_READLINE: return m_readline_module_natives(count);
        case MREG_READLINE_PROMISES: return m_readline_promises_natives(count);
        case MREG_READLINE_METHODS: return m_readline_methods_natives(count);
        case MREG_CONTROLLER_METHODS: return m_controller_methods_natives(count);
        case MREG_FETCH: return m_fetch_natives(count);
        case MREG_EVENTSOURCE_CTOR: return m_eventsource_ctor_natives(count);
        case MREG_EVENTSOURCE_METHODS: return m_eventsource_methods_natives(count);
        case MREG_WS_METHODS: return m_ws_methods_natives(count);
        case MREG_DNS: *count = 0; return kEmptyNatives;
        case MREG_NUMBER_GLOBAL: *count = 0; return kEmptyNatives;
        case MREG_DNS_PROMISES: return m_dns_promises_natives(count);
        case MREG_NUMBER_STATICS:
            *count = sizeof kNumberStaticsNatives / sizeof kNumberStaticsNatives[0];
            return kNumberStaticsNatives;
        case MREG_NUMBER_METHODS:
            *count = sizeof kNumberMethodNatives / sizeof kNumberMethodNatives[0];
            return kNumberMethodNatives;
        case MREG_DATE_CTOR: return m_date_ctor(count);
        case MREG_DATE_STATICS: return m_date_statics(count);
        case MREG_DATE_METHODS: return m_date_methods(count);
        case MREG_BUFFER_CTOR: return m_buffer_ctor(count);
        case MREG_BUFFER_STATICS: return m_buffer_statics(count);
        case MREG_BUFFER_METHODS: return m_buffer_methods(count);
        case MREG_FN_STRATUM:
            *count = sizeof kFnStratumNatives / sizeof kFnStratumNatives[0];
            return kFnStratumNatives;
        case MREG_FN_BASE:
            *count = sizeof kFnBaseNatives / sizeof kFnBaseNatives[0];
            return kFnBaseNatives;
        case MREG_PROCESS:
            *count = sizeof kProcessNatives / sizeof kProcessNatives[0];
            return kProcessNatives;
        case MREG_QUEUEMICROTASK:
            return m_queue_microtask_natives(count);
        case MREG_PROMISE_CTOR: return m_promise_ctor(count);
        case MREG_PROMISE_STATICS: return m_promise_statics(count);
        case MREG_PROMISE_METHODS: return m_promise_methods(count);
        case MREG_PROMISE_INTERNAL: return m_promise_internal(count);
        case MREG_ISFINITE:
            *count = sizeof kIsFiniteNatives / sizeof kIsFiniteNatives[0];
            return kIsFiniteNatives;
        case MREG_ENCODE_URI:
            return m_encode_uri_natives(count);
        case MREG_DECODE_URI:
            return m_decode_uri_natives(count);
        case MREG_STRING_STATICS:
            return m_string_statics(count);
        case MREG_SYMBOL_CTOR:
            *count = sizeof kSymbolCtorNatives / sizeof kSymbolCtorNatives[0];
            return kSymbolCtorNatives;
        case MREG_SYMBOL_STATICS:
            *count = sizeof kSymbolStatics / sizeof kSymbolStatics[0];
            return kSymbolStatics;
        case MREG_SYMBOL_METHODS:
            *count = sizeof kSymbolMethods / sizeof kSymbolMethods[0];
            return kSymbolMethods;
        case MREG_ERROR_METHODS:
            *count = sizeof kErrorMethodNatives / sizeof kErrorMethodNatives[0];
            return kErrorMethodNatives;
        case MREG_WEAKSET_CTOR: return m_weakset_ctor(count);
        case MREG_WEAKSET_METHODS: return m_weakset_methods(count);
        case MREG_WEAKMAP_CTOR: return m_weakmap_ctor(count);
        case MREG_WEAKMAP_METHODS: return m_weakmap_methods(count);
        case MREG_GLOBALTHIS:
            *count = 0; /* vm.c populates the object wholesale */
            return kEmptyNatives;
        case MREG_SETTIMEOUT: return m_set_timeout_natives(count);
        case MREG_CLEARTIMEOUT: return m_clear_timeout_natives(count);
        case MREG_TIMER: return m_timer_natives(count);
        case MREG_FS: return m_fs_natives(count);
        case MREG_FS_PROMISES: return m_fs_promises_natives(count);
        case MREG_PATH: return m_path_natives(count);
        case MREG_CRYPTO: return m_crypto_natives(count);
        case MREG_HASH: return m_hash_natives(count);
        case MREG_DIRENT: return m_dirent_natives(count);
        case MREG_HANDLE: return m_handle_natives(count);
        case MREG_STAT: return m_stat_natives(count);
        case MREG_ARRAY_CTOR: return m_array_ctor_natives(count);
        case MREG_ARRAY: return m_array_natives(count);
        case MREG_STRING: return m_string_natives(count);
        case MREG_ERROR:
            *count = sizeof kErrorNatives / sizeof kErrorNatives[0];
            return kErrorNatives;
        case MREG_ERROR_TYPE:
            *count = sizeof kTypeErrorNatives / sizeof kTypeErrorNatives[0];
            return kTypeErrorNatives;
        case MREG_ERROR_RANGE:
            *count = sizeof kRangeErrorNatives / sizeof kRangeErrorNatives[0];
            return kRangeErrorNatives;
        case MREG_ERROR_SYNTAX:
            *count = sizeof kSyntaxErrorNatives / sizeof kSyntaxErrorNatives[0];
            return kSyntaxErrorNatives;
        case MREG_ERROR_REF:
            *count = sizeof kRefErrorNatives / sizeof kRefErrorNatives[0];
            return kRefErrorNatives;
        case MREG_ERROR_EVAL:
            *count = sizeof kEvalErrorNatives / sizeof kEvalErrorNatives[0];
            return kEvalErrorNatives;
        case MREG_ERROR_URI:
            *count = sizeof kUriErrorNatives / sizeof kUriErrorNatives[0];
            return kUriErrorNatives;
        case MREG_ERROR_AGGREGATE:
            *count = sizeof kAggregateErrorNatives / sizeof kAggregateErrorNatives[0];
            return kAggregateErrorNatives;
        default: m_fatal("corrupt registry id %d", (int)id);
    }
    return NULL;
}

/* — the global object table — */

static const HostGlobal kGlobals[] = {
    {"console", MREG_CONSOLE, NULL, 0, 0, 0, 0},
    {"Math", MREG_MATH, kMathConsts, 8, 0, 0, 0},
    {"JSON", MREG_JSON, NULL, 0, 0, 0, 0},
    {"Object", MREG_OBJECT_CTOR, NULL, 0, 1, MREG_OBJECT, 20},
    {"Array", MREG_ARRAY_CTOR, NULL, 0, 1, MREG_ARRAY_STATIC, 4},
    {"Error", MREG_ERROR, NULL, 0, 1, MREG_ERROR_STATICS, 1},
    {"TypeError", MREG_ERROR_TYPE, NULL, 0, 1, 0, 0},
    {"RangeError", MREG_ERROR_RANGE, NULL, 0, 1, 0, 0},
    {"SyntaxError", MREG_ERROR_SYNTAX, NULL, 0, 1, 0, 0},
    {"ReferenceError", MREG_ERROR_REF, NULL, 0, 1, 0, 0},
    {"EvalError", MREG_ERROR_EVAL, NULL, 0, 1, 0, 0},
    {"URIError", MREG_ERROR_URI, NULL, 0, 1, 0, 0},
    {"AggregateError", MREG_ERROR_AGGREGATE, NULL, 0, 1, 0, 0},
    {"Set", MREG_SET_CTOR, NULL, 0, 1, 0, 0},
    {"WeakSet", MREG_WEAKSET_CTOR, NULL, 0, 1, 0, 0},
    {"WeakMap", MREG_WEAKMAP_CTOR, NULL, 0, 1, 0, 0},
    {"setTimeout", MREG_SETTIMEOUT, NULL, 0, 1, 0, 0},
    {"clearTimeout", MREG_CLEARTIMEOUT, NULL, 0, 1, 0, 0},
    {"Map", MREG_MAP_CTOR, NULL, 0, 1, MREG_MAP_STATIC, 1},
    {"String", MREG_STRING_CTOR, NULL, 0, 1, MREG_STRING_STATICS, 3},
    {"Boolean", MREG_BOOLEAN, NULL, 0, 1, 0, 0},
    {"Number", MREG_NUMBER_CTOR, kNumberConsts, 8, 1, MREG_NUMBER_STATICS, 6},
    {"NaN", MREG_NUMBER_GLOBAL, kNanConsts, 1, 2, 0, 0},
    {"Infinity", MREG_NUMBER_GLOBAL, kInfinityConsts, 1, 2, 0, 0},
    {"Date", MREG_DATE_CTOR, NULL, 0, 1, MREG_DATE_STATICS, 2},
    {"Buffer", MREG_BUFFER_CTOR, NULL, 0, 1, MREG_BUFFER_STATICS, 3},
    {"isNaN", MREG_ISNAN, NULL, 0, 1, 0, 0},
    {"ArrayBuffer", MREG_ARRAYBUFFER_CTOR, NULL, 0, 1, MREG_ARRAYBUFFER_STATICS, 1},
    {"Int8Array", MREG_INT8_CTOR, kTaBytes1, 1, 1, MREG_TYPEDARRAY_STATICS, 2},
    {"Uint8Array", MREG_UINT8_CTOR, kTaBytes1, 1, 1, MREG_UINT8_STATICS, 2},
    {"Uint8ClampedArray", MREG_UINT8CLAMPED_CTOR, kTaBytes1, 1, 1, MREG_TYPEDARRAY_STATICS, 2},
    {"Int16Array", MREG_INT16_CTOR, kTaBytes2, 1, 1, MREG_TYPEDARRAY_STATICS, 2},
    {"Uint16Array", MREG_UINT16_CTOR, kTaBytes2, 1, 1, MREG_TYPEDARRAY_STATICS, 2},
    {"Int32Array", MREG_INT32_CTOR, kTaBytes4, 1, 1, MREG_TYPEDARRAY_STATICS, 2},
    {"Uint32Array", MREG_UINT32_CTOR, kTaBytes4, 1, 1, MREG_TYPEDARRAY_STATICS, 2},
    {"Float32Array", MREG_FLOAT32_CTOR, kTaBytes4, 1, 1, MREG_TYPEDARRAY_STATICS, 2},
    {"Float64Array", MREG_FLOAT64_CTOR, kTaBytes8, 1, 1, MREG_TYPEDARRAY_STATICS, 2},
    {"DataView", MREG_DATAVIEW_CTOR, NULL, 0, 1, 0, 0},
    {"TextDecoder", MREG_TEXTDECODER_CTOR, NULL, 0, 1, 0, 0},
    {"TextEncoder", MREG_TEXTENCODER_CTOR, NULL, 0, 1, 0, 0},
    {"btoa", MREG_BTOA, NULL, 0, 1, 0, 0},
    {"atob", MREG_ATOB, NULL, 0, 1, 0, 0},
    {"DOMException", MREG_DOMEXCEPTION_CTOR, NULL, 0, 1, 0, 0},
    {"structuredClone", MREG_STRUCTURED_CLONE, NULL, 0, 1, 0, 0},
    {"fetch", MREG_FETCH, NULL, 0, 1, 0, 0},
    {"EventSource", MREG_EVENTSOURCE_CTOR, kESConsts, 3, 1, 0, 0},
    {"Headers", MREG_HEADERS_CTOR, NULL, 0, 1, 0, 0},
    {"AbortController", MREG_CONTROLLER_CTOR, NULL, 0, 1, 0, 0},
    {"AbortSignal", MREG_SIGNAL_CTOR, NULL, 0, 1, MREG_SIGNAL_STATICS, 2},
    {"RegExp", MREG_REGEXP_CTOR, NULL, 0, 1, MREG_REGEXP_STATICS, 1},
    {"parseInt", MREG_PARSE_INT, NULL, 0, 1, 0, 0},
    {"parseFloat", MREG_PARSE_FLOAT, NULL, 0, 1, 0, 0},
    {"setInterval", MREG_SETINTERVAL, NULL, 0, 1, 0, 0},
    {"clearInterval", MREG_CLEARINTERVAL, NULL, 0, 1, 0, 0},
    {"setImmediate", MREG_SETIMMEDIATE, NULL, 0, 1, 0, 0},
    {"clearImmediate", MREG_CLEARIMMEDIATE, NULL, 0, 1, 0, 0},
    {"URL", MREG_URL_CTOR, NULL, 0, 1, 0, 0},
    {"URLSearchParams", MREG_URLSEARCHPARAMS_CTOR, NULL, 0, 1, 0, 0},
    {"encodeURIComponent", MREG_ENCODE_URI_C, NULL, 0, 1, 0, 0},
    {"decodeURIComponent", MREG_DECODE_URI_C, NULL, 0, 1, 0, 0},
    {"encodeURI", MREG_ENCODE_URI, NULL, 0, 1, 0, 0},
    {"decodeURI", MREG_DECODE_URI, NULL, 0, 1, 0, 0},
    {"isFinite", MREG_ISFINITE, NULL, 0, 1, 0, 0},
    {"queueMicrotask", MREG_QUEUEMICROTASK, NULL, 0, 1, 0, 0},
    {"performance", MREG_PERFORMANCE, NULL, 0, 0, 0, 0},
    {"process", MREG_PROCESS, NULL, 0, 0, 0, 0},
    {"Promise", MREG_PROMISE_CTOR, NULL, 0, 1, MREG_PROMISE_STATICS, 8},
    {"Symbol", MREG_SYMBOL_CTOR, NULL, 0, 1, MREG_SYMBOL_STATICS, 2},
    {"WeakRef", MREG_WREF_CTOR, NULL, 0, 1, 0, 0},
    {"FinalizationRegistry", MREG_FREG_CTOR, NULL, 0, 1, 0, 0},
    {"globalThis", MREG_GLOBALTHIS, NULL, 0, 0, 0, 0},
    {"Iterator", MREG_ITERATOR, NULL, 0, 1, MREG_ITERATOR_STATICS, 2},
    {"Function", 0, NULL, 0, 1, 0, 0},
};

const HostGlobal* host_globals(uint32_t* count) {
    *count = sizeof kGlobals / sizeof kGlobals[0];
    return kGlobals;
}

static const char* const* sScriptArgv = NULL;
static int sScriptArgc = 0;
void m_host_set_script_argv(const char* const* argv, int argc) {
    sScriptArgv = argv;
    sScriptArgc = argc;
}
int m_script_argc(void) { return sScriptArgc; }
const char* m_script_arg(int i) {
    if (!sScriptArgv || i < 0 || i >= sScriptArgc) return NULL;
    return sScriptArgv[i];
}

int host_global_index(const char* name) {
    uint32_t count;
    const HostGlobal* g = host_globals(&count);
    for (uint32_t i = 0; i < count; i++)
        if (strcmp(g[i].name, name) == 0) return (int)i;
    return -1;
}
