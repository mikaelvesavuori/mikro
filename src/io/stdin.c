/*
 * process.stdin — see stdin.h for the contract. This file owns the fd-0
 * read path, the 'data'/'end'/'close' emission, and the C-consumer table
 * the readline interface hooks into. Line splitting lives with the
 * consumer (readline.c), not here.
 */
#include "stdin.h"
#include "loop.h"
#include "events.h"
#include "gc.h"
#include "host.h"
#include "codec.h"

#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <strings.h> /* strncasecmp */
#include <sys/stat.h>

/* encodings ids (the Process::setEncoding parser stores one) */
#define ENC_NONE    0 /* Buffer chunks */
#define ENC_UTF8    1
#define ENC_LATIN1  2 /* ascii/binary ride the same unit-per-byte decode */
#define ENC_HEX     3
#define ENC_BASE64  4
#define ENC_UTF16LE 5

static MValue sStdin  = M_UNDEFINED; /* rooted (see roots_stdin) */
static int    sStarted;              /* fd 0 currently in the poll loop */
static int    sEof;                  /* sticky EOF latch */
static int    sEncoding = ENC_NONE;
/* a split multi-byte sequence carries across reads (utf8/utf16le) */
static uint8_t sTail[4];
static size_t  sTailLen;

static MStdinBytesFn sBytes[MIKRO_STDIN_CONSUMERS];
static MStdinEofFn   sEofFn[MIKRO_STDIN_CONSUMERS];
static MValue        sCtx[MIKRO_STDIN_CONSUMERS];
static uint8_t       sConsumerActive[MIKRO_STDIN_CONSUMERS];
static uint8_t       sConsumerEofSent[MIKRO_STDIN_CONSUMERS];

static MValue value_key(const char* s) {
    return m_ptr_value(m_string_new(s, (uint32_t)strlen(s)));
}

static void emit_data(VM* vm, const uint8_t* p, size_t n); /* defined below */

int m_stdin_add_consumer(MStdinBytesFn bytes, MStdinEofFn eof, MValue ctx) {
    for (int i = 0; i < MIKRO_STDIN_CONSUMERS; i++) {
        if (sConsumerActive[i]) continue;
        sBytes[i] = bytes;
        sEofFn[i] = eof;
        sCtx[i] = ctx;
        sConsumerActive[i] = 1;
        sConsumerEofSent[i] = 0;
        return i;
    }
    return -1;
}

void m_stdin_del_consumer(int id) {
    if (id < 0 || id >= MIKRO_STDIN_CONSUMERS) return;
    sConsumerActive[id] = 0;
    sCtx[id] = M_UNDEFINED;
    sBytes[id] = NULL;
    sEofFn[id] = NULL;
}

static void consumers_eof(VM* vm) {
    for (int i = 0; i < MIKRO_STDIN_CONSUMERS; i++) {
        if (!sConsumerActive[i] || sConsumerEofSent[i]) continue;
        sConsumerEofSent[i] = 1;
        if (sEofFn[i]) sEofFn[i](vm, sCtx[i]);
    }
}

static void consumers_bytes(VM* vm, const uint8_t* p, size_t n) {
    for (int i = 0; i < MIKRO_STDIN_CONSUMERS; i++) {
        if (!sConsumerActive[i]) continue;
        if (sBytes[i]) sBytes[i](vm, p, n, sCtx[i]);
    }
}

static void roots_stdin(void) {
    if (sStdin != M_UNDEFINED) gc_mark_v(sStdin);
    for (int i = 0; i < MIKRO_STDIN_CONSUMERS; i++)
        if (sConsumerActive[i] && sCtx[i] != M_UNDEFINED) gc_mark_v(sCtx[i]);
}

void stdin_gc_boot(void) { gc_add_roots(roots_stdin); }

/* regular-file stdin replay: kqueue/epoll never signal EOF for a
 * regular file (offset == size reads as "not readable" forever), so
 * the file's bytes are gathered at registration and replayed through
 * the normal delivery path at the first loop turn — after the script's
 * synchronous epilogue, when listeners exist. Pipes and TTYs keep the
 * event-driven path (they raise a real EOF event). */
static uint8_t* sRegBuf;
static size_t   sRegLen;
#define MIKRO_STDIN_FILE_MAX (16u * 1024u * 1024u) /* pipe instead */

/* the shared EOF tail: flush the multi-byte stash as one 'data',
 * fire 'end' (the stream law: consumers observe 'end' first), then
 * the C consumers (readline flushes its partial line and emits its
 * own 'close'), then 'close' on the stream itself */
static void stdin_eof_finish(VM* vm) {
    if (sTailLen) {
        MValue arg = m_ptr_value(m_string_new((const char*)sTail, (uint32_t)sTailLen));
        sTailLen = 0;
        m_ee_emit_n(vm, sStdin, "data", &arg, 1);
    }
    sTailLen = 0;
    m_ee_emit_n(vm, sStdin, "end", NULL, 0);
    consumers_eof(vm);
    m_ee_emit_n(vm, sStdin, "close", NULL, 0);
}

static void m_stdin_reg_replay(VM* vm, void* ud) {
    (void)ud;
    if (sRegBuf) {
        consumers_bytes(vm, sRegBuf, sRegLen);
        emit_data(vm, sRegBuf, sRegLen);
        free(sRegBuf);
        sRegBuf = NULL;
        sRegLen = 0;
    }
    sEof = 1;
    sStarted = 0;
    stdin_eof_finish(vm);
}

void m_stdin_ensure_flowing(void) {
    if (sStarted || sEof) return;
    struct stat st;
    if (fstat(0, &st) == 0 && S_ISREG(st.st_mode)) {
        size_t cap = 4096, len = 0;
        uint8_t* buf = malloc(cap);
        if (!buf) m_fatal("out of memory");
        for (;;) {
            if (len == cap) {
                if (cap >= MIKRO_STDIN_FILE_MAX) {
                    free(buf);
                    m_fatal("stdin file exceeds the Mikro profile bound (16 MiB) — pipe it instead");
                }
                cap *= 2;
                if (cap > MIKRO_STDIN_FILE_MAX) cap = MIKRO_STDIN_FILE_MAX;
                buf = realloc(buf, cap);
                if (!buf) m_fatal("out of memory");
            }
            ssize_t r = read(0, buf + len, cap - len);
            if (r < 0) break; /* S_ISREG: EAGAIN/EINTR cannot usefully retry here */
            if (r == 0) break;
            len += (size_t)r;
        }
        sRegBuf = buf;
        sRegLen = len;
        if (m_ctimer_add(0, m_stdin_reg_replay, NULL) == -1) {
            free(sRegBuf); sRegBuf = NULL; sRegLen = 0;
            m_fatal("stdin: no C-timer slot for the regular-file replay");
        }
        sStarted = 1;
        return;
    }
    if (loop_add(0, MIKRO_POLL_READ) == 0) sStarted = 1;
}

MValue m_stdin_value(void) { return sStdin; }

/* ───────────────────── 'data' emission ───────────────────── */

/* the byte offset just past the last complete UTF-8 sequence; a trailing
 * partial sequence (need continuation bytes we don't have yet) is left
 * to the tail stash. Not a validator — m_string_new does the real
 * decode — this only decides where to cut. */
static size_t utf8_full_len(const uint8_t* p, size_t n) {
    size_t i = 0, last = 0;
    while (i < n) {
        uint8_t c = p[i];
        size_t len = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
        if (i + len > n) break; /* incomplete tail sequence */
        i += len;
        last = i;
    }
    return last;
}

static MString* decode_utf8_tailed(const uint8_t* p, size_t n) {
    size_t total = sTailLen + n;
    uint8_t* all = malloc(total);
    if (!all) m_fatal("out of memory");
    memcpy(all, sTail, sTailLen);
    memcpy(all + sTailLen, p, n);
    size_t full = utf8_full_len(all, total);
    MString* s = m_string_new((const char*)all, (uint32_t)full);
    memcpy(sTail, all + full, total - full);
    sTailLen = total - full;
    free(all);
    return s;
}

static void emit_data(VM* vm, const uint8_t* p, size_t n) {
    MValue arg;
    switch (sEncoding) {
    case ENC_NONE:
        arg = m_buffer_value(m_buffer_new(m_string_latin1((const char*)p, (uint32_t)n)));
        break;
    case ENC_UTF8:
        arg = m_ptr_value(decode_utf8_tailed(p, n));
        break;
    case ENC_LATIN1:
        arg = m_ptr_value(m_string_latin1((const char*)p, (uint32_t)n));
        break;
    case ENC_HEX: {
        char* out = malloc(2 * n + 1);
        if (!out) m_fatal("out of memory");
        hex_encode(p, n, out);
        arg = m_ptr_value(m_string_new(out, (uint32_t)(2 * n)));
        free(out);
        break;
    }
    case ENC_BASE64: {
        /* b64_encode_len's +1 is the NUL slot, not a payload byte */
        size_t ln = 4 * ((n + 2) / 3);
        char* out = malloc(ln + 1);
        if (!out) m_fatal("out of memory");
        b64_encode(p, n, 0, out);
        arg = m_ptr_value(m_string_new(out, (uint32_t)ln));
        free(out);
        break;
    }
    case ENC_UTF16LE: {
        /* unit-per-2-bytes little endian; an odd trailing byte stashes */
        size_t total = sTailLen + n;
        uint8_t* all = malloc(total);
        if (!all) m_fatal("out of memory");
        memcpy(all, sTail, sTailLen);
        memcpy(all + sTailLen, p, n);
        size_t full = total & ~(size_t)1;
        uint16_t* units = malloc((full / 2) * sizeof(uint16_t));
        if (!units) m_fatal("out of memory");
        for (size_t i = 0; i < full / 2; i++)
            units[i] = (uint16_t)(all[2 * i] | ((uint16_t)all[2 * i + 1] << 8));
        arg = m_ptr_value(full ? m_string_units(units, (uint32_t)(full / 2))
                               : m_string_new("", 0));
        memcpy(sTail, all + full, total - full);
        sTailLen = total - full;
        free(units);
        free(all);
        break;
    }
    default:
        arg = m_buffer_value(m_buffer_new(m_string_latin1((const char*)p, (uint32_t)n)));
        break;
    }
    m_ee_emit_n(vm, sStdin, "data", &arg, 1);
}

void m_stdin_ready(VM* vm, int fd, int ev) {
    if (fd != 0 || sEof) return;
    if (!(ev & MIKRO_POLL_READ)) return; /* ERR/HUP raise READ in the loop */
    uint8_t buf[65536];
    ssize_t n = read(0, buf, sizeof buf);
    if (n > 0) {
        consumers_bytes(vm, buf, (size_t)n);
        emit_data(vm, buf, (size_t)n);
        return;
    }
    if (n < 0 && errno == EAGAIN) return;
    /* EOF (read() == 0) or a hard read error: either way the pipe is
     * done — unregister first so quiescence exit works, then fire the
     * C consumers (readline settles its iterator/'close'), then the
     * stream's 'end' and 'close' */
    sEof = 1;
    if (sStarted) { loop_del(0); sStarted = 0; }
    stdin_eof_finish(vm);
}

/* decode one line's bytes with the encoding in effect; readline splits
 * on the raw \n byte (a 0x0A byte never appears inside a multi-byte
 * UTF-8 sequence, so the utf8/latin1 families split correctly). Lines
 * are always utf8-decoded when no encoding is set (node's decode law) */
MString* m_stdin_decode_line(VM* vm, const uint8_t* p, size_t n) {
    (void)vm;
    switch (sEncoding) {
    case ENC_LATIN1:
    case ENC_HEX:
    case ENC_BASE64:
        return m_string_latin1((const char*)p, (uint32_t)n);
    case ENC_UTF16LE: {
        size_t pairs = n / 2;
        uint16_t* units = malloc(pairs * sizeof(uint16_t) + sizeof(uint16_t));
        if (!units) m_fatal("out of memory");
        for (size_t i = 0; i < pairs; i++)
            units[i] = (uint16_t)(p[2 * i] | ((uint16_t)p[2 * i + 1] << 8));
        MString* s = pairs ? m_string_units(units, (uint32_t)pairs)
                           : m_string_new("", 0);
        free(units);
        return s;
    }
    case ENC_UTF8:
    case ENC_NONE:
    default:
        return m_string_new((const char*)p, (uint32_t)n);
    }
}

/* ───────────────────── the stdin object ───────────────────── */

/* on/addListener/once — the shared emitter impls plus the flow-on-attach
 * law (a listener on a flowing event must start the read) */
static MValue native_stdin_on(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MValue r = m_ee_on_call(vm, thisv, args, argc);
    m_stdin_ensure_flowing();
    return r;
}
static MValue native_stdin_once(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MValue r = m_ee_once_call(vm, thisv, args, argc);
    m_stdin_ensure_flowing();
    return r;
}

static MValue native_stdin_set_encoding(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    if (argc < 1 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "The \"encoding\" argument must be of type string");
    MString* s = m_as_string(args[0]);
    char* u8 = m_str_utf8dup(s);
    int enc = -1;
    if (!strcasecmp(u8, "utf8") || !strcasecmp(u8, "utf-8") || !strcasecmp(u8, "unicode")) enc = ENC_UTF8;
    else if (!strcasecmp(u8, "latin1") || !strcasecmp(u8, "ascii") || !strcasecmp(u8, "binary")) enc = ENC_LATIN1;
    else if (!strcasecmp(u8, "hex")) enc = ENC_HEX;
    else if (!strcasecmp(u8, "base64")) enc = ENC_BASE64;
    else if (!strcasecmp(u8, "base64url")) enc = ENC_BASE64;
    else if (!strcasecmp(u8, "utf16le") || !strcasecmp(u8, "ucs2") || !strcasecmp(u8, "ucs-2")) enc = ENC_UTF16LE;
    if (enc < 0) {
        char msg[160];
        snprintf(msg, sizeof msg, "Unknown encoding: %.64s", u8);
        free(u8);
        m_throw_named(vm, "TypeError", "%s", msg);
    }
    free(u8);
    sEncoding = enc;
    sTailLen = 0; /* a stale multi-byte stash must not leak across encodings */
    return thisv;
}

static MValue native_stdin_pause(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    if (sStarted) { loop_del(0); sStarted = 0; }
    return thisv;
}

static MValue native_stdin_resume(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    m_stdin_ensure_flowing();
    return thisv;
}

static const MNativeEntry kStdinNatives[] = {
    {"on", native_stdin_on},
    {"addListener", native_stdin_on},
    {"once", native_stdin_once},
    {"setEncoding", native_stdin_set_encoding},
    {"pause", native_stdin_pause},
    {"resume", native_stdin_resume},
};
const MNativeEntry* m_stdin_natives(uint32_t* count) {
    *count = sizeof kStdinNatives / sizeof kStdinNatives[0];
    return kStdinNatives;
}

MValue m_stdin_object_new(VM* vm) {
    if (sStdin != M_UNDEFINED) return sStdin;
    MObject* stdinObj = m_object_new();
    m_object_set(stdinObj, value_key("isTTY"), isatty(0) ? M_TRUE : M_FALSE);
    m_object_set(stdinObj, value_key("fd"), m_number_value(0));
    /* the emitter surface: raw shared natives for the non-flowing set,
     * flowing wrappers for on/addListener/once (MREG_STDIN) */
    static const struct { const char* name; int regIdx; MRegId src; } kBoth[] = {
        {"off", 3, MREG_EVENTS_METHODS},
        {"removeListener", 4, MREG_EVENTS_METHODS},
        {"removeAllListeners", 5, MREG_EVENTS_METHODS},
        {"emit", 6, MREG_EVENTS_METHODS},
        {"setMaxListeners", 7, MREG_EVENTS_METHODS},
        {"listenerCount", 8, MREG_EVENTS_METHODS},
    };
    /* MREG_STDIN [0..2] are on/addListener/once — the flowing wrappers */
    for (uint32_t k = 0; k < 3; k++) {
        uint32_t base = m_registry_offset(MREG_STDIN, k);
        MFn* fn = m_native_fn_at(vm, base);
        const char* nm = kStdinNatives[k].name;
        m_native_fn_set_name(fn, nm);
        m_object_set(stdinObj,
                     m_ptr_value(m_string_new(nm, (uint32_t)strlen(nm))),
                     m_fn_value(fn));
    }
    for (size_t i = 0; i < sizeof kBoth / sizeof kBoth[0]; i++) {
        uint32_t base = m_registry_offset(kBoth[i].src, (uint32_t)kBoth[i].regIdx);
        MFn* fn = m_native_fn_at(vm, base);
        m_native_fn_set_name(fn, kBoth[i].name);
        m_object_set(stdinObj,
                     m_ptr_value(m_string_new(kBoth[i].name, (uint32_t)strlen(kBoth[i].name))),
                     m_fn_value(fn));
    }
    /* setEncoding/pause/resume (MREG_STDIN 3..5) */
    for (uint32_t k = 3; k < sizeof kStdinNatives / sizeof kStdinNatives[0]; k++) {
        uint32_t base = m_registry_offset(MREG_STDIN, k);
        MFn* fn = m_native_fn_at(vm, base);
        const char* nm = kStdinNatives[k].name;
        m_native_fn_set_name(fn, nm);
        m_object_set(stdinObj,
                     m_ptr_value(m_string_new(nm, (uint32_t)strlen(nm))),
                     m_fn_value(fn));
    }
    sStdin = m_obj_value(stdinObj);
    return sStdin;
}
