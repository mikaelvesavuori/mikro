/*
 * node:readline — see readline.h for the contract. The interface state
 * lives in hidden properties on the interface object (\x01q lines,
 * \x01qq question queue, \x01np parked next() promise, …); no C slots, so
 * the GC sees everything through the object graph. The C-level hook into
 * stdin (m_stdin_add_consumer) hands us raw bytes; line splitting happens
 * here.
 */
#include "readline.h"
#include "stdin.h"
#include "events.h"
#include "host.h"
#include "value.h"
#include "gc.h"

#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

static MValue hidden_key(const char* s) {
    char buf[64];
    size_t n = snprintf(buf, sizeof buf, "\x01%s", s);
    return m_ptr_value(m_string_new(buf, (uint32_t)n));
}

static MValue value_key(const char* s) {
    return m_ptr_value(m_string_new(s, (uint32_t)strlen(s)));
}

static void arr_shift(MArray* a) {
    if (!a->len) return;
    for (uint32_t i = 1; i < a->len; i++) a->items[i - 1] = a->items[i];
    m_array_resize(a, a->len - 1);
}

static MArray* rl_arr(MObject* rl, const char* hkey) {
    MValue v = m_object_get(rl, hidden_key(hkey));
    return m_is_arr(v) ? m_as_arr(v) : NULL;
}

static int rl_flag(MObject* rl, const char* hkey) {
    MValue v = m_object_get(rl, hidden_key(hkey));
    return m_is_number(v) && m_as_double(v) != 0;
}

static int rl_brand(MObject* rl) {
    return rl && m_is_number(m_object_get(rl, hidden_key("rid")));
}

static void brand_or_throw(VM* vm, MValue thisv) {
    if (!m_is_obj(thisv) || !rl_brand(m_as_obj(thisv)))
        m_throw_named(vm, "TypeError",
                      "readline interface method called on a non-Interface receiver");
}

static int rl_truthy(MValue v) {
    if (v == M_UNDEFINED || v == M_NULL || v == M_FALSE) return 0;
    if (m_is_number(v)) return m_as_double(v) != 0;
    return 1;
}

/* write a JS string to the interface's output (falls back to raw stdout) */
static void rl_write_output(VM* vm, MValue outV, MString* s) {
    char* u8 = m_str_utf8dup(s);
    if (!u8) m_fatal("out of memory");
    size_t n = strlen(u8);
    if (m_is_obj(outV)) {
        MValue w = m_object_get(m_as_obj(outV), value_key("write"));
        if (m_is_fn(w)) {
            MValue arg[1] = { m_ptr_value(m_string_new(u8, (uint32_t)n)) };
            m_call_value(vm, w, outV, arg, 1);
            free(u8);
            return;
        }
    }
    fwrite(u8, 1, n, stdout);
    fflush(stdout);
    free(u8);
}

static MValue iter_result(MValue value, int done) {
    MObject* o = m_object_new();
    m_object_set(o, value_key("value"), value);
    m_object_set(o, value_key("done"), done ? M_TRUE : M_FALSE);
    return m_obj_value(o);
}

/* one line, ready to dispatch: strip a trailing CR, queue it for the
 * iterator, settle a parked next()/question, fire the event.
 * isEofTail: the EOF-flushed unterminated final line — node delivers it
 * to 'line' listeners and the async iterator but NOT to a pending
 * question (the question never fires/settles) */
static void deliver_line(VM* vm, MObject* rl, const uint8_t* p, size_t n, int isEofTail) {
    MString* lineS = m_stdin_decode_line(vm, p, n);
    MValue lineV = m_ptr_value(lineS);
    /* the question queue — a callback, or a promise in promises mode;
     * the EOF tail line never reaches it (node's law) */
    MArray* qq = rl_arr(rl, "qq");
    if (qq && qq->len && !isEofTail) {
        MValue head = qq->items[0];
        arr_shift(qq);
        if (m_is_fn(head)) {
            MValue a[1] = { lineV };
            m_call_value(vm, head, m_obj_value(rl), a, 1);
        } else if (m_is_promise(head)) {
            m_promise_settle(vm, m_as_promise(head), 1, lineV);
        }
    }
    /* history (node caps at 30, shifts the front) */
    MArray* hist = rl_arr(rl, "history");
    if (hist) {
        if (hist->len >= 30) arr_shift(hist);
        m_array_set(hist, hist->len, lineV);
    }
    /* the async-iterator queue / parked next() */
    MValue np = m_object_get(rl, hidden_key("np"));
    if (m_is_promise(np)) {
        m_object_set(rl, hidden_key("np"), M_UNDEFINED);
        m_promise_settle(vm, m_as_promise(np), 1, iter_result(lineV, 0));
    } else {
        MArray* q = rl_arr(rl, "q");
        if (q) m_array_set(q, q->len, lineV);
    }
    m_ee_emit_n(vm, m_obj_value(rl), "line", &lineV, 1);
}

static void rl_on_bytes(VM* vm, const uint8_t* p, size_t n, MValue ctx) {
    if (!m_is_obj(ctx)) return;
    MObject* rl = m_as_obj(ctx);
    if (rl_flag(rl, "closed")) return;
    MValue cur = m_object_get(rl, hidden_key("rbuf"));
    size_t curLen = m_is_string(cur) ? (size_t)m_as_string(cur)->len : 0;
    if (curLen + n > MIKRO_STDIN_LINE_MAX)
        m_fatal("stdin line exceeds the Mikro profile bound (1 MiB)");
    uint8_t* all = malloc(curLen + n ? curLen + n : 1);
    if (!all) m_fatal("out of memory");
    if (curLen) {
        const uint16_t* units = m_as_string(cur)->units;
        for (size_t i = 0; i < curLen; i++) all[i] = (uint8_t)units[i];
    }
    memcpy(all + curLen, p, n);
    size_t total = curLen + n, start = 0, i = 0;
    while (i < total) {
        uint8_t c = all[i];
        if (c == 0x0A) {
            deliver_line(vm, rl, all + start, i - start, 0);
            i++;
            start = i;
        } else if (c == 0x0D) {
            if (i + 1 == total) break; /* \r vs \r\n disambiguation is next byte's job */
            deliver_line(vm, rl, all + start, i - start, 0);
            i += (all[i + 1] == 0x0A) ? 2 : 1; /* \r\n pairs, lone \r */
            start = i;
        } else i++;
    }
    size_t rem = total - start;
    m_object_set(rl, hidden_key("rbuf"),
                 m_ptr_value(m_string_latin1((const char*)all + start, (uint32_t)rem)));
    free(all);
}

static void rl_on_eof(VM* vm, MValue ctx) {
    if (!m_is_obj(ctx)) return;
    MObject* rl = m_as_obj(ctx);
    if (rl_flag(rl, "closed")) return;
    /* an unterminated final line is still a line (node's law) */
    MValue cur = m_object_get(rl, hidden_key("rbuf"));
    if (m_is_string(cur) && m_as_string(cur)->len) {
        size_t n = m_as_string(cur)->len;
        const uint16_t* units = m_as_string(cur)->units;
        /* a lone trailing \r at EOF terminates the final line (node) */
        if (n > 0 && units[n - 1] == 0x0D) n--;
        uint8_t* bytes = malloc(n + 1);
        if (!bytes) m_fatal("out of memory");
        for (size_t i = 0; i < n; i++) bytes[i] = (uint8_t)units[i];
        deliver_line(vm, rl, bytes, n, 1);
        free(bytes);
        m_object_set(rl, hidden_key("rbuf"), m_ptr_value(m_string_new("", 0)));
    }
    m_object_set(rl, hidden_key("closed"), m_number_value(1));
    MValue idV = m_object_get(rl, hidden_key("rid"));
    if (m_is_number(idV)) m_stdin_del_consumer((int)m_as_double(idV));
    /* settle a parked next() with done:true (node's law); a pending
     * question callback never fires (node's law either) */
    MValue np = m_object_get(rl, hidden_key("np"));
    if (m_is_promise(np)) {
        m_object_set(rl, hidden_key("np"), M_UNDEFINED);
        m_promise_settle(vm, m_as_promise(np), 1, iter_result(M_UNDEFINED, 1));
    }
    m_ee_emit_n(vm, m_obj_value(rl), "close", NULL, 0);
}

/* ───────────────────── the receiver methods ───────────────────── */

static MValue native_rl_question(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    brand_or_throw(vm, thisv);
    MObject* rl = m_as_obj(thisv);
    if (rl_flag(rl, "closed"))
        m_throw_named(vm, "Error", "readline was closed");
    if (argc < 1 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "The \"query\" argument must be of type string");
    MValue cb = (argc >= 1 && m_is_fn(args[argc - 1])) ? args[argc - 1] : M_UNDEFINED;
    /* node: the query writes only when a continuation exists — a callback,
     * or promises mode (the promise is the continuation); question(query)
     * with neither prints nothing */
    if (rl_flag(rl, "prom") || cb != M_UNDEFINED)
        rl_write_output(vm, m_object_get(rl, value_key("output")), m_as_string(args[0]));
    MArray* qq = rl_arr(rl, "qq");
    if (!qq) m_throw_named(vm, "TypeError", "readline interface state is corrupted");
    if (rl_flag(rl, "prom")) {
        if (cb != M_UNDEFINED)
            m_throw_named(vm, "TypeError",
                          "node:readline/promises question() takes no callback — it returns a Promise");
        MPromise* p = m_promise_new();
        MValue pv = m_promise_value(p);
        m_array_set(qq, qq->len, pv);
        return pv;
    }
    if (cb == M_UNDEFINED)
        return M_UNDEFINED; /* node allows question() with no callback — waits silently */
    m_array_set(qq, qq->len, cb);
    return M_UNDEFINED;
}

static MValue native_rl_prompt(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    brand_or_throw(vm, thisv);
    MObject* rl = m_as_obj(thisv);
    MValue p = m_object_get(rl, hidden_key("rp"));
    if (!m_is_string(p)) p = m_ptr_value(m_string_new("> ", 2));
    rl_write_output(vm, m_object_get(rl, value_key("output")), m_as_string(p));
    return M_UNDEFINED;
}

static MValue native_rl_set_prompt(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    brand_or_throw(vm, thisv);
    if (argc < 1 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "The \"prompt\" argument must be of type string");
    m_object_set(m_as_obj(thisv), hidden_key("rp"), args[0]);
    return M_UNDEFINED;
}

static MValue native_rl_get_prompt(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    brand_or_throw(vm, thisv);
    MValue p = m_object_get(m_as_obj(thisv), hidden_key("rp"));
    return m_is_string(p) ? p : m_ptr_value(m_string_new("> ", 2));
}

static MValue native_rl_close(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    brand_or_throw(vm, thisv);
    MObject* rl = m_as_obj(thisv);
    if (rl_flag(rl, "closed")) return M_UNDEFINED; /* idempotent */
    m_object_set(rl, hidden_key("closed"), m_number_value(1));
    MValue idV = m_object_get(rl, hidden_key("rid"));
    if (m_is_number(idV)) m_stdin_del_consumer((int)m_as_double(idV));
    MValue np = m_object_get(rl, hidden_key("np"));
    if (m_is_promise(np)) {
        m_object_set(rl, hidden_key("np"), M_UNDEFINED);
        m_promise_settle(vm, m_as_promise(np), 1, iter_result(M_UNDEFINED, 1));
    }
    m_ee_emit_n(vm, thisv, "close", NULL, 0);
    return M_UNDEFINED;
}

static MValue native_rl_next(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    brand_or_throw(vm, thisv);
    MObject* rl = m_as_obj(thisv);
    MArray* q = rl_arr(rl, "q");
    if (q && q->len) {
        MValue lineV = q->items[0];
        arr_shift(q);
        MPromise* p = m_promise_new();
        m_promise_settle(vm, p, 1, iter_result(lineV, 0));
        return m_promise_value(p);
    }
    if (rl_flag(rl, "closed")) {
        MPromise* p = m_promise_new();
        m_promise_settle(vm, p, 1, iter_result(M_UNDEFINED, 1));
        return m_promise_value(p);
    }
    MValue parked = m_object_get(rl, hidden_key("np"));
    if (m_is_promise(parked))
        m_throw_named(vm, "TypeError", "readline interface already has a pending next()");
    MPromise* p = m_promise_new();
    MValue pv = m_promise_value(p);
    m_object_set(rl, hidden_key("np"), pv);
    return pv;
}

static MValue native_rl_async_iterator(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    brand_or_throw(vm, thisv);
    return thisv;
}

static const MNativeEntry kReadlineMethodsNatives[] = {
    {"question", native_rl_question},
    {"prompt", native_rl_prompt},
    {"setPrompt", native_rl_set_prompt},
    {"getPrompt", native_rl_get_prompt},
    {"close", native_rl_close},
    {"next", native_rl_next},
    {"asyncIterator", native_rl_async_iterator},
};
const MNativeEntry* m_readline_methods_natives(uint32_t* count) {
    *count = sizeof kReadlineMethodsNatives / sizeof kReadlineMethodsNatives[0];
    return kReadlineMethodsNatives;
}

/* ───────────────────── createInterface ───────────────────── */

static MValue default_stdout(VM* vm) {
    int pi = host_global_index("process");
    if (pi >= 0) {
        MValue p = m_vm_global_at(vm, pi);
        if (m_is_obj(p)) {
            MValue so = m_object_get(m_as_obj(p), value_key("stdout"));
            if (so != M_UNDEFINED) return so;
        }
    }
    return M_UNDEFINED;
}

static MValue create_interface_impl(VM* vm, MValue* args, uint32_t argc, int promises) {
    MValue inputV = M_UNDEFINED, outputV = M_UNDEFINED, terminalV = M_UNDEFINED;
    if (argc >= 1 && args[0] != M_UNDEFINED && args[0] != M_NULL) {
        if (!m_is_obj(args[0]))
            m_throw_named(vm, "TypeError", "The \"options\" argument must be of type object");
        MObject* o = m_as_obj(args[0]);
        inputV = m_object_get(o, value_key("input"));
        outputV = m_object_get(o, value_key("output"));
        terminalV = m_object_get(o, value_key("terminal"));
    }
    MValue stdinV = m_stdin_value();
    if (inputV == M_UNDEFINED || inputV == M_NULL) {
        inputV = stdinV;
    } else if (inputV != stdinV) {
        m_throw_named(vm, "Error",
                      "ERR_MIKRO_UNSUPPORTED: node:readline supports input: process.stdin only (mikro has no node streams)");
    }
    MValue stdoutV = default_stdout(vm);
    if (outputV == M_UNDEFINED || outputV == M_NULL) {
        outputV = stdoutV;
    } else if (!m_is_obj(outputV) ||
               !m_is_fn(m_object_get(m_as_obj(outputV), value_key("write")))) {
        m_throw_named(vm, "TypeError",
                      "The \"output\" option must be a writable stream (an object with a write(chunk) method)");
    }
    int terminal = (terminalV == M_UNDEFINED || terminalV == M_NULL)
                       ? isatty(0)
                       : rl_truthy(terminalV);

    MObject* rl = m_object_new();
    m_object_set(rl, value_key("input"), inputV);
    m_object_set(rl, value_key("output"), outputV == M_UNDEFINED ? M_NULL : outputV);
    m_object_set(rl, value_key("terminal"), terminal ? M_TRUE : M_FALSE);
    m_object_set(rl, value_key("history"), m_arr_value(m_array_new()));
    m_object_set(rl, value_key("line"), m_ptr_value(m_string_new("", 0)));
    m_object_set(rl, hidden_key("q"), m_arr_value(m_array_new()));
    m_object_set(rl, hidden_key("qq"), m_arr_value(m_array_new()));
    m_object_set(rl, hidden_key("np"), M_UNDEFINED);
    m_object_set(rl, hidden_key("rp"), m_ptr_value(m_string_new("> ", 2)));
    m_object_set(rl, hidden_key("rbuf"), m_ptr_value(m_string_new("", 0)));
    m_object_set(rl, hidden_key("closed"), m_number_value(0));
    m_object_set(rl, hidden_key("prom"), m_number_value(promises ? 1 : 0));
    {
        /* own method faces from MREG_READLINE_METHODS (7 natives):
         * question/prompt/setPrompt/getPrompt/close + next; the
         * @@asyncIterator self-reference plants under the symbol key */
        static const char* kOwn[] = { "question", "prompt", "setPrompt", "getPrompt",
                                      "close",    "next" };
        for (uint32_t k = 0; k < sizeof kOwn / sizeof kOwn[0]; k++) {
            MFn* fn = m_native_fn_at(vm, m_registry_offset(MREG_READLINE_METHODS, k));
            m_native_fn_set_name(fn, kOwn[k]);
            m_object_set(rl,
                         m_ptr_value(m_string_new(kOwn[k], (uint32_t)strlen(kOwn[k]))),
                         m_fn_value(fn));
        }
        /* the well-known @@asyncIterator key — the same law the response
         * body tier uses: resolve Symbol.asyncIterator off the Symbol
         * global; fall back to the plain string key */
        MFn* aiFn = m_native_fn_at(vm, m_registry_offset(MREG_READLINE_METHODS, 6));
        MValue aiKey = M_UNDEFINED;
        int gi = host_global_index("Symbol");
        MValue sv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
        if (m_is_fn(sv)) {
            FnProp* fp = fnprops_find(m_as_fn(sv));
            if (fp && fp->props)
                aiKey = m_object_get(fp->props,
                                     m_ptr_value(m_string_ascii("asyncIterator")));
        }
        if (aiKey != M_UNDEFINED)
            m_object_set(rl, aiKey, m_fn_value(aiFn));
    }
    {
        /* the emitter face — the shared natives (raw: no flow hook) */
        static const struct { const char* name; uint32_t regIdx; } kEmitter[] = {
            { "on", 0 }, { "addListener", 1 }, { "once", 2 }, { "off", 3 },
            { "removeListener", 4 }, { "removeAllListeners", 5 }, { "emit", 6 },
            { "setMaxListeners", 7 }, { "listenerCount", 8 },
        };
        for (uint32_t k = 0; k < sizeof kEmitter / sizeof kEmitter[0]; k++) {
            MFn* fn = m_native_fn_at(vm, m_registry_offset(MREG_EVENTS_METHODS, kEmitter[k].regIdx));
            m_native_fn_set_name(fn, kEmitter[k].name);
            m_object_set(rl,
                         m_ptr_value(m_string_new(kEmitter[k].name, (uint32_t)strlen(kEmitter[k].name))),
                         m_fn_value(fn));
        }
    }
    int id = m_stdin_add_consumer(rl_on_bytes, rl_on_eof, m_obj_value(rl));
    if (id < 0)
        m_throw_named(vm, "Error",
                      "ERR_MIKRO_UNSUPPORTED: too many open readline interfaces (4)");
    m_object_set(rl, hidden_key("rid"), m_number_value((double)id));
    m_stdin_ensure_flowing();
    return m_obj_value(rl);
}

static MValue native_readline_create_interface(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    return create_interface_impl(vm, args, argc, 0);
}
static MValue native_readline_create_interface_promises(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    return create_interface_impl(vm, args, argc, 1);
}

static const MNativeEntry kReadlineModuleNatives[] = {
    {"createInterface", native_readline_create_interface},
};
static const MNativeEntry kReadlinePromisesNatives[] = {
    {"createInterface", native_readline_create_interface_promises},
};
const MNativeEntry* m_readline_module_natives(uint32_t* count) {
    *count = sizeof kReadlineModuleNatives / sizeof kReadlineModuleNatives[0];
    return kReadlineModuleNatives;
}
const MNativeEntry* m_readline_promises_natives(uint32_t* count) {
    *count = sizeof kReadlinePromisesNatives / sizeof kReadlinePromisesNatives[0];
    return kReadlinePromisesNatives;
}
