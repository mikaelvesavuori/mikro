/*
 * node:events — EventEmitter, the exact measured surface:
 * on / addListener / once / off / removeListener / removeAllListeners /
 * emit / listenerCount /
 * setMaxListeners (storing the limit; no warnings ever — the slice has
 * no logger to warn through). Instances are plain objects with a hidden
 * "\x01L" map from event name to an array of { fn, once } entry objects.
 * emit() iterates a snapshot of the handler array taken at call time
 * (once-entries are removed before invocation). Listener errors propagate
 * (they throw like any call in the engine). `this` inside a listener is
 * the emitter, per Node.
 */
#include "events.h"
#include "object.h"
#include "gc.h"
#include "vm.h"
#include "value.h"
#include "host.h"
#include <math.h>

#include <stdlib.h>
#include <string.h>

static MString* ee_key(const char* s) { return m_string_new(s, (uint32_t)strlen(s)); }

/* cached by the runtime when it wires the node:events namespace; factory
 * (`new`-less) construction grafts it onto the fresh object */
static MObject* ee_methods_proto = NULL;
void ee_set_methods_proto(MObject* proto) { ee_methods_proto = proto; }
MObject* m_ee_methods_proto(void) { return ee_methods_proto; }

static MObject* ee_map(VM* vm, MValue thisv, int create) {
    (void)vm;
    MObject* self = m_as_obj(thisv);
    MValue v = m_object_get(self, m_ptr_value(ee_key("\x01L")));
    if (m_is_obj(v)) return m_as_obj(v);
    if (!create) return NULL;
    MObject* map = m_object_new();
    m_object_set(self, m_ptr_value(ee_key("\x01L")), m_obj_value(map));
    return map;
}

static MArray* ee_list(VM* vm, MObject* map, MString* name, int create) {
    (void)vm;
    MValue v = m_object_get(map, m_ptr_value(name));
    if (m_is_arr(v)) return m_as_arr(v);
    if (!create) return NULL;
    MArray* a = m_array_new();
    m_object_set(map, m_ptr_value(name), m_arr_value(a));
    return a;
}

static MObject* ee_entry(VM* vm, MValue fn, int once) {
    (void)vm;
    MObject* e = m_object_new();
    m_object_set(e, m_ptr_value(ee_key("fn")), fn);
    m_object_set(e, m_ptr_value(ee_key("once")),
                 m_number_value((double)once));
    return e;
}

static MValue ee_this_or_new(VM* vm, MValue thisv, MObject** selfOut) {
    (void)vm;
    if (m_is_obj(thisv)) {
        *selfOut = m_as_obj(thisv);
        return thisv;
    }
    /* factory call: new EventEmitter() without `new` works, like Node */
    MObject* o = m_object_new();
    if (ee_methods_proto) o->proto = ee_methods_proto;
    *selfOut = o;
    return m_obj_value(o);
}

static MValue native_ee_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    MObject* self;
    ee_this_or_new(vm, thisv, &self);
    (void)self;
    /* nothing else to initialize: the map is created lazily on first use */
    if (m_is_obj(thisv)) return thisv;
    return m_obj_value(self);
}

static MValue native_ee_on(VM* vm, MValue thisv, MValue* args, uint32_t argc, int once) {
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "EventEmitter method called on a non-EventEmitter receiver");
    if (argc < 2 || !m_is_string(args[0]) || !m_is_fn(args[1]))
        m_throw_named(vm, "TypeError", "EventEmitter.on: expected (eventName, listener)");
    MObject* map = ee_map(vm, thisv, 1);
    MArray* list = ee_list(vm, map, m_as_string(args[0]), 1);
    m_array_set(list, list->len, m_obj_value(ee_entry(vm, args[1], once)));
    return thisv;
}
static MValue native_ee_on_impl(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    return native_ee_on(vm, thisv, args, argc, 0);
}
static MValue native_ee_once_impl(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    return native_ee_on(vm, thisv, args, argc, 1);
}

static MValue native_ee_remove_listener(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "EventEmitter method called on a non-EventEmitter receiver");
    if (argc < 2 || !m_is_string(args[0]) || !m_is_fn(args[1]))
        m_throw_named(vm, "TypeError", "EventEmitter.removeListener: expected (eventName, listener)");
    MObject* map = ee_map(vm, thisv, 0);
    if (!map) return thisv;
    MArray* list = ee_list(vm, map, m_as_string(args[0]), 0);
    if (!list) return thisv;
    /* Node removes the most recently added matching listener */
    for (uint32_t i = list->len; i-- > 0;) {
        MValue e = list->items[i];
        if (!m_is_obj(e)) continue;
        MValue fn = m_object_get(m_as_obj(e), m_ptr_value(ee_key("fn")));
        if (fn == args[1]) {
            for (uint32_t j = i + 1; j < list->len; j++)
                list->items[j - 1] = list->items[j];
            m_array_resize(list, list->len - 1);
            return thisv;
        }
    }
    return thisv;
}

static MValue native_ee_remove_all(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "EventEmitter method called on a non-EventEmitter receiver");
    MObject* map = ee_map(vm, thisv, 0);
    if (!map) return thisv;
    if (argc >= 1 && args[0] != M_UNDEFINED) {
        if (!m_is_string(args[0]))
            m_throw_named(vm, "TypeError", "EventEmitter.removeAllListeners: eventName must be a string");
        m_object_set(map, m_ptr_value(m_as_string(args[0])), m_arr_value(m_array_new()));
        return thisv;
    }
    MObject* fresh = m_object_new();
    m_object_set(m_as_obj(thisv), m_ptr_value(ee_key("\x01L")), m_obj_value(fresh));
    return thisv;
}

static MValue native_ee_listener_count(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "EventEmitter.listenerCount called on a non-EventEmitter receiver");
    if (argc < 1 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "EventEmitter.listenerCount: expected (eventName)");
    MObject* map = ee_map(vm, thisv, 0);
    MArray* list = map ? ee_list(vm, map, m_as_string(args[0]), 0) : NULL;
    return m_number_value(list ? (double)list->len : 0.0);
}

static MValue native_ee_set_max_listeners(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "EventEmitter method called on a non-EventEmitter receiver");
    if (argc < 1) m_throw_named(vm, "TypeError", "EventEmitter.setMaxListeners requires a number");
    double d = m_to_number_value(vm, args[0]);
    if (isnan(d)) m_throw_named(vm, "TypeError", "EventEmitter.setMaxListeners: value must be a number");
    m_object_set(m_as_obj(thisv), m_ptr_value(ee_key("\x01max")), m_number_value(d));
    return thisv;
}

/* shared emit path for native_ee_emit and m_ee_emit_n */
static MValue ee_emit_core(VM* vm, MValue thisv, const char* ename, size_t elen,
                           MValue* args, uint32_t argc) {
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "EventEmitter.emit called on a non-EventEmitter receiver");
    MObject* map = ee_map(vm, thisv, 0);
    MArray* list = map ? ee_list(vm, map, m_string_new(ename, (uint32_t)elen), 0) : NULL;
    if (!list || list->len == 0) {
        if (elen == 5 && memcmp(ename, "error", 5) == 0) {
            /* Node semantics: 'error' with no listener throws the argument */
            if (argc >= 1) m_throw(vm, args[0]);
            m_throw_named(vm, "Error", "Unhandled 'error' event");
        }
        return M_FALSE;
    }
    /* snapshot — once-entries are spliced out before invocation */
    MArray* snap = m_array_new();
    m_array_resize(snap, list->len);
    for (uint32_t i = 0; i < list->len; i++) snap->items[i] = list->items[i];
    MArray* keep = m_array_new();
    for (uint32_t i = 0; i < snap->len; i++) {
        MValue e = snap->items[i];
        if (!m_is_obj(e)) continue;
        MObject* eo = m_as_obj(e);
        MValue onceV = m_object_get(eo, m_ptr_value(ee_key("once")));
        int once = onceV != M_UNDEFINED && m_to_number_value(vm, onceV) != 0;
        if (!once) m_array_set(keep, keep->len, e);
    }
    m_array_resize(list, keep->len);
    for (uint32_t i = 0; i < keep->len; i++) list->items[i] = keep->items[i];
    for (uint32_t i = 0; i < snap->len; i++) {
        MValue e = snap->items[i];
        if (!m_is_obj(e)) continue;
        MValue fn = m_object_get(m_as_obj(e), m_ptr_value(ee_key("fn")));
        if (!m_is_fn(fn)) continue;
        m_call_value(vm, fn, thisv, args, argc);
        /* events.once: an entry carrying a pending promise settles it
         * with the emitted argument tuple (the once splice already
         * removed the entry before invocation) */
        MValue pend = m_object_get(m_as_obj(e),
                                   m_ptr_value(ee_key("\x01promise")));
        if (pend != M_UNDEFINED && m_is_promise(pend)) {
            MArray* tuple = m_array_new();
            m_array_resize(tuple, argc);
            for (uint32_t j = 0; j < argc; j++) tuple->items[j] = args[j];
            m_promise_settle(vm, m_as_promise(pend), 1, m_arr_value(tuple));
        }
    }
    return M_TRUE;
}

void m_ee_emit_n(VM* vm, MValue emitter, const char* event, MValue* args, uint32_t argc) {
    ee_emit_core(vm, emitter, event, strlen(event), args, argc);
}

int m_ee_emit_n_handled(VM* vm, MValue emitter, const char* event,
                        MValue* args, uint32_t argc) {
    return ee_emit_core(vm, emitter, event, strlen(event), args, argc) == M_TRUE;
}

static MValue native_ee_emit(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (argc < 1 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "EventEmitter.emit: expected (eventName, ...args)");
    MString* name = m_as_string(args[0]);
    char* nm = m_str_utf8dup(name); /* event names: ASCII by convention; the units->bytes boundary */
    MValue r = ee_emit_core(vm, thisv, nm, strlen(nm), args + 1, argc - 1);
    free(nm);
    return r;
}

/* the shared no-op body for events.once's one-shot entries — the emit
 * path itself settles the pending promise; the listener only signals
 * once-ness through the splice law */
static MValue native_ee_once_listener(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    return M_UNDEFINED;
}
/* events.once(emitter, eventName) → Promise<[…args]> — resolves on the
 * next emit of `eventName` with the emitted argument tuple. Errors
 * propagate from the once splice exactly like a regular listener. */
static MValue native_ee_module_once(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 2 || !m_is_obj(args[0]) || !m_is_string(args[1]))
        m_throw_named(vm, "TypeError", "events.once: expected (emitter, eventName)");
    MPromise* p = m_promise_new();
    MObject* map = ee_map(vm, args[0], 1);
    MArray* list = ee_list(vm, map, m_as_string(args[1]), 1);
    MFn* listener = m_native_fn_at(vm, m_registry_offset(MREG_EVENTS_CTOR, 2));
    m_native_fn_set_name(listener, "onceListener");
    MObject* entry = ee_entry(vm, m_fn_value(listener), 1);
    m_object_set(entry, m_ptr_value(ee_key("\x01promise")), m_promise_value(p));
    m_array_set(list, list->len, m_obj_value(entry));
    return m_promise_value(p);
}

MValue m_ee_on_call(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    return native_ee_on_impl(vm, thisv, args, argc);
}
MValue m_ee_once_call(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    return native_ee_once_impl(vm, thisv, args, argc);
}

static const MNativeEntry kEventEmitterCtorNatives[] = {
    {"EventEmitter", native_ee_ctor},
    {"once", native_ee_module_once},
    {"onceListener", native_ee_once_listener},
};
static const MNativeEntry kEventEmitterMethodsNatives[] = {
    {"on", native_ee_on_impl},
    {"addListener", native_ee_on_impl},
    {"once", native_ee_once_impl},
    {"off", native_ee_remove_listener},
    {"removeListener", native_ee_remove_listener},
    {"removeAllListeners", native_ee_remove_all},
    {"emit", native_ee_emit},
    {"setMaxListeners", native_ee_set_max_listeners},
    {"listenerCount", native_ee_listener_count},
};

const MNativeEntry* m_ee_ctor_natives(uint32_t* count) {
    *count = sizeof kEventEmitterCtorNatives / sizeof kEventEmitterCtorNatives[0];
    return kEventEmitterCtorNatives;
}
const MNativeEntry* m_ee_methods_natives(uint32_t* count) {
    *count = sizeof kEventEmitterMethodsNatives / sizeof kEventEmitterMethodsNatives[0];
    return kEventEmitterMethodsNatives;
}

/* — GC integration: the C-cached emitter-methods proto is a root — */
static void roots_events(void) {
    if (ee_methods_proto) gc_mark_any(ee_methods_proto);
}

void events_gc_boot(void) { gc_add_roots(roots_events); }
