/*
 * vm-props.c — the property tier of the interpreter core, extracted
 * from vm.c: the *_recv family (named get/set, symbol get/set, index
 * get, fn-receiver get, the super set). The dispatch loop in vm.c and
 * the natives in object.c reach these through vm-internal.h; the
 * module-boundary rules and the invariants live in vm.c's banner and
 * docs/internals.md (the flat-object law, the named side-table law).
 */
#include "vm.h"
#include "gc.h"
#include "host.h"
#include "value.h"
#include "object.h"
#include "regex.h"
#include "native-lengths.h" /* the resident spec-length table */
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <unistd.h>
#include "vm-internal.h" /* Frame/VM + the shared prop-tier prototypes */

MValue get_fn_prop_recv(VM* vm, MValue receiver, MFn* f, MString* name) {
    MValue fobj = m_fn_value(f);
        /* the restricted-properties law (node-probed): every function
         * value throws TypeError on 'caller'/'arguments' get — they do
         * not exist as own properties (hasOwnProperty stays false);
         * the throw replaces the prototype-link walk. The message is
         * node's exact spec text (byte probe). */
        if (name_is(name, "caller") || name_is(name, "arguments"))
            m_throw_named(vm, "TypeError",
                "'caller', 'callee', and 'arguments' properties may not "
                "be accessed on strict mode functions or the arguments "
                "objects for calls to them");
        /* an own "name"/"length" (a static member, or a plain
         * assignment) shadows the synthesized virtual owns — node's
         * DefineClassElement law: statics are DefineOwnProperty'd over
         * the ctor's intrinsic owns. Accessors shadow too (a static
         * getter fires, per [[Get]]). */
        /* an own static shadows (DefineClassElement law); otherwise
         * constructor resolves through the fn's [[Prototype]] chain —
         * the first own `constructor` wins (node probes: every plain or
         * extends-chained fn's constructor === %Function%; generator/
         * async/asyncgen faces answer their family ctor; own statics
         * decide first) */
        if (name_is(name, "constructor")) {
            FnProp* fp0 = fnprops_find(m_as_fn(fobj));
            if (fp0 && fp0->props) {
                MValue k0 = m_ptr_value(name);
                MAccessor* acc0 = m_object_find_accessor(fp0->props, k0);
                if (acc0)
                    return acc0->get != M_UNDEFINED
                        ? m_call_value(vm, acc0->get, fobj, NULL, 0)
                        : M_UNDEFINED;
                MValue* own0 = m_object_find(fp0->props, k0);
                if (own0) return *own0;
            }
            MValue cur = m_next_proto_value(vm, fobj);
            MValue kctor = m_ptr_value(m_key_ascii("constructor"));
            for (int d = 0; d < 8 && cur != M_NULL &&
                             cur != M_UNDEFINED; d++) {
                MObject* o = NULL;
                if (m_is_obj(cur)) o = m_as_obj(cur);
                else if (m_is_fn(cur)) {
                    FnProp* q = fnprops_find(m_as_fn(cur));
                    if (q && q->props) o = q->props;
                }
                if (o) {
                    MValue* sl = m_object_find(o, kctor);
                    if (sl) return *sl;
                }
                cur = m_next_proto_value(vm, cur);
            }
            return M_UNDEFINED;
        }
        int synthSuppress = 0; /* an intrinsic-delete tombstone: the
            * synthesis must not resurrect the deleted own — the chain
            * walk below answers (spec: the absent own falls through
            * to %Function.prototype%'s own length/name) */
        if (name_is(name, "name") || name_is(name, "length")) {
            FnProp* fp = fnprops_find(m_as_fn(fobj));
            if (fp && fp->props) {
                MValue k3 = m_ptr_value(name);
                MAccessor* acc = m_object_find_accessor(fp->props, k3);
                if (acc) {
                    if (acc->get == M_UNDEFINED) return M_UNDEFINED;
                    return m_call_value(vm, acc->get, receiver, NULL, 0);
                }
                MValue* own = m_object_find(fp->props, k3);
                if (own) {
                    int isAcc;
                    uint8_t at = m_object_own_attrs(fp->props, k3, &isAcc);
                    if (!isAcc && at == MP_PROTO_SLOT) {
                        synthSuppress = 1; /* tombstone: fall through */
                    } else {
                        return *own;
                    }
                }
            }
            if (!synthSuppress && name_is(name, "name"))
                return m_ptr_value(m_string_new(m_as_fn(fobj)->name,
                                         (uint32_t)strlen(m_as_fn(fobj)->name)));
            if (!synthSuppress) {
            double d = fn_length_value(vm, m_as_fn(fobj));
            if (d < 0) return M_UNDEFINED;
            return m_number_value(d);
            }
        }
        FnProp* p = fnprops_find(m_as_fn(fobj));
        if (p && p->props) {
            MAccessor* acc = m_object_find_accessor(p->props,
                                                    m_ptr_value(name));
            if (acc) {
                if (acc->get == M_UNDEFINED) return M_UNDEFINED;
                return m_call_value(vm, acc->get, receiver, NULL, 0);
            }
            MValue* recl = m_object_find(p->props, m_ptr_value(name));
            if (recl) {
                int isAccR;
                uint8_t atR = m_object_own_attrs(p->props,
                                                 m_ptr_value(name),
                                                 &isAccR);
                if (!isAccR && atR == MP_PROTO_SLOT) {
                    /* intrinsic-delete tombstone: absent — the chain
                     * walk below answers (spec OrdinaryGet) */
                } else {
                    return *recl;
                }
            }
            /* the statics don't own the name: fall through — the trio
             * (below) serves class receivers like any Object */
        }
        /* (after the chain walk misses, the record system has
         * spoken; the fp chain carries the real Function.prototype
         * residents) */
        /* the fnProto link: the typed-array kind ctors
         * inherit the %TypedArray% statics (of/from) through it — walk
         * the chain before answering undefined; a resident fn with no
         * explicit link chains to %Function.prototype% (bind/call/
         * apply/toString and whatever lands there) */
        {
            /* the chain walk: statics live on Fns' props side-tables or
             * on plain objects (an object or null is a legal runtime
             * retarget); accessors fire per hop with the receiver,
             * spec [[Get]] — never the five synthesized-face names:
             * the receiver's own face wins OrdinaryGet first. The walk
             * checks the current node (spec: own first), then hops */
            MValue curV = fobj;
            int synth = name_is_synth_face(name) && !synthSuppress;
            for (int depth = 0; !synth && depth < 8; depth++) {
                if (m_is_obj(curV)) {
                    MObject* q = m_as_obj(curV);
                    MAccessor* acc = m_object_find_accessor(q, m_ptr_value(name));
                    if (acc) {
                        if (acc->get == M_UNDEFINED) return M_UNDEFINED;
                        return m_call_value(vm, acc->get, receiver, NULL, 0);
                    }
                    MValue* sl = m_object_find(q, m_ptr_value(name));
                    if (sl) {
                        int isAcc;
                        uint8_t at = m_object_own_attrs(q, m_ptr_value(name),
                                                        &isAcc);
                        if (!isAcc && at == MP_PROTO_SLOT) {
                            /* intrinsic-delete tombstone: absent */
                        } else {
                            return *sl;
                        }
                    }
                    curV = m_next_proto_value(vm, curV);
                    if (curV == M_NULL || curV == M_UNDEFINED) break;
                    continue;
                }
                if (m_is_fn(curV)) {
                    FnProp* q = fnprops_find(m_as_fn(curV));
                    if (q && q->props) {
                        MAccessor* acc = m_object_find_accessor(q->props,
                                                                m_ptr_value(name));
                        if (acc) {
                            if (acc->get == M_UNDEFINED) return M_UNDEFINED;
                            return m_call_value(vm, acc->get, receiver, NULL, 0);
                        }
                        MValue* sl = m_object_find(q->props,
                                                   m_ptr_value(name));
                        if (sl) {
                            int isAcc;
                            uint8_t at = m_object_own_attrs(q->props,
                                                            m_ptr_value(name),
                                                            &isAcc);
                            if (!isAcc && at == MP_PROTO_SLOT) {
                                /* intrinsic-delete tombstone: absent */
                            } else {
                                return *sl;
                            }
                        }
                    }
                    curV = m_next_proto_value(vm, curV);
                    if (curV == M_NULL || curV == M_UNDEFINED) break;
                    continue;
                }
                break; /* a family link: out of the profile */
            }
        }
        /* (the fp chain walk above serves Function.prototype.toString
         * / the Object trio as records; a deleted intrinsic reads
         * undefined, node-true) */
        /* a fn whose props own other statics but not prototype keeps
         * its plain-prototype face (the class mint's own "prototype"
         * lives in p->props and was served above) */
        if (name_is(name, "prototype")) {
            MFn* f = m_as_fn(fobj);
            if (f->idx & MFN_NATIVE && !f->boundTarget)
                return M_UNDEFINED; /* spec: non-constructor natives carry
                                       no own .prototype — node truth.
                                       Bound trampolines are marked
                                       MFN_NATIVE too, but they are
                                       constructors (IsConstructor of
                                       their bound target) and do carry
                                       an own .prototype when assigned */
            if (!(f->idx & MFN_NATIVE)) {
                /* spec: async functions carry no .prototype own
                 * (and neither do arrows/methods) — the full
                 * constructible predicate decides */
                if (!vm->root || f->idx >= vm->root->functionsCount)
                    return M_UNDEFINED;
                if (!fn_has_prototype_slot(&vm->root->functions[f->idx],
                                           f))
                    return M_UNDEFINED;
            }
            return plain_proto_value(vm, f);
        }
        if (p) return M_UNDEFINED;
        return M_UNDEFINED;
    return M_UNDEFINED;
}

MValue get_prop_recv(VM* vm, MValue receiver, MValue obj, MString* name) {
    if (m_is_obj(obj)) return get_prop_walk(vm, receiver, obj, name);
    if (m_is_sym(obj)) {
        /* symbol primitives: the spec's prototype surface — description
         * is the getter (computed here; primitives are not objects, the
         * accessor lives for the Symbol.prototype object receiver) */
        if (name_is(name, "description")) {
            MSymbol* s = m_as_sym(obj);
            if (!s->desc) return M_UNDEFINED;
            return m_ptr_value(m_string_new(s->desc,
                                            (uint32_t)strlen(s->desc)));
        }
        if (name_is(name, "constructor"))
            return prim_constructor(vm, "Symbol");
        { MValue v; if (kind_proto_get(vm, obj, kind_proto_obj(vm, "Symbol"), name, &v)) return v; }
        return M_UNDEFINED;
    }
    if (m_is_arr(obj)) {
        MArray* a = m_as_arr(obj);
        if (a->named) { /* the engine-minted named keys — own reads */
            MValue* slot = m_object_find(a->named, m_ptr_value(name));
            if (slot) return *slot;
            MAccessor* nacc = m_object_find_accessor(a->named,
                                                     m_ptr_value(name));
            if (nacc)
                return nacc->get != M_UNDEFINED
                           ? m_call_value(vm, nacc->get, receiver, NULL, 0)
                           : M_UNDEFINED;
        }
        if (name_is(name, "length")) return m_number_value((double)a->len);
        if (name_is(name, "constructor"))
            /* containers answer their ctor (Map/Set/Promise/Date/Buffer
             * already did through their arms; the array slot answered
             * undefined) */
            return prim_constructor(vm, "Array");
        /* the walker handles own index intercept + the per-instance
         * override + Array.prototype + Object.prototype (spec order) */
        return get_prop_walk(vm, receiver, obj, name);
    }
    if (m_is_string(obj)) {
        if (name_is(name, "length")) return m_number_value((double)m_as_string(obj)->len);
        {
            uint32_t ix;
            if (m_key_to_index(m_ptr_value(name), &ix)) {
                MString* s = m_as_string(obj);
                if (ix < s->len)
                    return m_ptr_value(m_string_units(s->units + ix, 1));
                /* out-of-bounds indices are absent own props — the
                 * kind chain answers next (spec OrdinaryGet) */
            }
        }
        { MValue v; if (kind_proto_get(vm, obj, kind_proto_obj(vm, "String"), name, &v)) return v; }
        if (name_is(name, "constructor"))
            return prim_constructor(vm, "String");
        return M_UNDEFINED;
    }
    if (m_is_fn(obj))
        return get_fn_prop_recv(vm, receiver, m_as_fn(obj), name);
    if (m_is_map(obj)) {
        MMap* mp = m_as_map(obj);
        if (mp->protoV != M_UNDEFINED)
            /* the runtime wire — it shadows the entire intrinsic
             * facets (a null wire leaves .add/.size/.get unreadable,
             * node-true) */
            return get_prop_walk(vm, receiver, obj, name);
        if (mp->weak) {
            /* WeakMap: object-only keys, no size/length surface (spec),
             * four methods, ctor answers its own name */
        { MValue v; if (kind_proto_get(vm, obj, kind_proto_obj(vm, "WeakMap"), name, &v)) return v; }
            if (name_is(name, "constructor"))
                return prim_constructor(vm, "WeakMap");
            return M_UNDEFINED;
        }
        /* "size" is the spec face; "length" mirrors the Set container view */
        if (name_is(name, "size") || name_is(name, "length"))
            return m_number_value((double)m_map_len(mp));
        { MValue v; if (kind_proto_get(vm, obj, kind_proto_obj(vm, "Map"), name, &v)) return v; }
        if (name_is(name, "constructor"))
            return prim_constructor(vm, "Map");
        return get_prop_walk(vm, receiver, obj, name);
    }
    if (m_is_promise(obj)) {
        MPromise* p = m_as_promise(obj);
        /* the carrier named layer first — an own .then/.catch/… shadows
         * the intrinsic chain exactly as node sees it (spy then fires) */
        if (p->named) {
            MValue* slot = m_object_find(p->named, m_ptr_value(name));
            if (slot) return *slot;
            MAccessor* nacc = m_object_find_accessor(p->named,
                                                     m_ptr_value(name));
            if (nacc)
                return nacc->get != M_UNDEFINED
                           ? m_call_value(vm, nacc->get, receiver, NULL, 0)
                           : M_UNDEFINED;
        }
        if (carrier_wire_present(obj))
            return get_prop_walk(vm, receiver, obj, name);
        /* the kind-prototype chain — a monkeypatched .then/.catch/
         * .finally (data or accessor, own on the intrinsic or shadowed
         * per chain) shadows the native arms the same way node sees it;
         * the flat fast arms stay as the unshadowed defaults */
        { MValue v; if (kind_proto_get(vm, obj, kind_proto_obj(vm, "Promise"), name, &v)) return v; }
        if (name_is(name, "then"))
            return m_fn_value(m_native_fn_at_impl(vm, sSegOff[MREG_PROMISE_METHODS] + 0));
        if (name_is(name, "catch"))
            return m_fn_value(m_native_fn_at_impl(vm, sSegOff[MREG_PROMISE_METHODS] + 1));
        if (name_is(name, "finally"))
            return m_fn_value(m_native_fn_at_impl(vm, sSegOff[MREG_PROMISE_METHODS] + 2));
        if (name_is(name, "constructor"))
            return prim_constructor(vm, "Promise");
        /* the per-instance retarget (Object.setPrototypeOf(p, x)) and
         * its chain live outside the intrinsic facets — the shared
         * walker covers every hop kind */
        return get_prop_walk(vm, receiver, obj, name);
    }
    if (m_is_hash(obj)) {
        if (name_is(name, "update"))
            return m_fn_value(m_native_fn_at_impl(vm, sSegOff[MREG_HASH] + 0));
        if (name_is(name, "digest"))
            return m_fn_value(m_native_fn_at_impl(vm, sSegOff[MREG_HASH] + 1));
        return M_UNDEFINED;
    }
    if (m_is_cipher(obj)) {
        if (name_is(name, "update"))
            return m_fn_value(m_native_fn_at_impl(vm, sSegOff[MREG_CIPHER_METHODS] + 0));
        if (name_is(name, "final"))
            return m_fn_value(m_native_fn_at_impl(vm, sSegOff[MREG_CIPHER_METHODS] + 1));
        if (name_is(name, "getAuthTag"))
            return m_fn_value(m_native_fn_at_impl(vm, sSegOff[MREG_CIPHER_METHODS] + 2));
        if (name_is(name, "setAuthTag"))
            return m_fn_value(m_native_fn_at_impl(vm, sSegOff[MREG_CIPHER_METHODS] + 3));
        if (name_is(name, "setAAD"))
            return m_fn_value(m_native_fn_at_impl(vm, sSegOff[MREG_CIPHER_METHODS] + 4));
        return M_UNDEFINED;
    }
    if (m_is_buffer(obj)) {
        MBuffer* b = m_as_buffer(obj);
        if (name_is(name, "length"))
            return m_number_value((double)b->data->len);
        if (name_is(name, "toString"))
            return m_fn_value(m_native_fn_at_impl(vm, sSegOff[MREG_BUFFER_METHODS] + 0));
        if (name_is(name, "subarray"))
            return m_fn_value(m_native_fn_at_impl(vm, sSegOff[MREG_BUFFER_METHODS] + 1));
        if (name_is(name, "equals"))
            return m_fn_value(m_native_fn_at_impl(vm, sSegOff[MREG_BUFFER_METHODS] + 2));
        if (name_is(name, "constructor"))
            return prim_constructor(vm, "Buffer");
        return M_UNDEFINED;
    }
    if (m_is_arraybuffer(obj)) {
        MArrayBuffer* b = m_as_arraybuffer(obj);
        if (b->named) { /*  the named store — own keys
             * answer first, shadowing the internal-slot palette (a
             * defineProperty(ta, "length") shadow must win) and the
             * kind-prototype chain */
            MValue* nslot = m_object_find(b->named, m_ptr_value(name));
            if (nslot) return *nslot;
            MAccessor* nacc = m_object_find_accessor(b->named,
                                                     m_ptr_value(name));
            if (nacc)
                return nacc->get != M_UNDEFINED
                           ? m_call_value(vm, nacc->get, receiver, NULL, 0)
                           : M_UNDEFINED;
        }
        if (carrier_wire_present(obj))
            return get_prop_walk(vm, receiver, obj, name);
        { MValue v; if (kind_proto_get(vm, obj, kind_proto_obj(vm, "ArrayBuffer"), name, &v)) return v; }
        if (name_is(name, "byteLength"))
            return m_number_value((double)b->byteLength);
        if (name_is(name, "detached"))
            return M_FALSE; /* permanently false — nothing detaches */
        if (name_is(name, "slice"))
            return m_fn_value(m_native_fn_at_impl(vm,
                sSegOff[MREG_ARRAYBUFFER_METHODS] + 0));
        if (name_is(name, "constructor"))
            return prim_constructor(vm, "ArrayBuffer");
        /* the per-instance retarget and its chain (every hop kind) */
        return get_prop_walk(vm, receiver, obj, name);
    }
    if (m_is_typedarray(obj)) {
        MTypedArray* t = m_as_typedarray(obj);
        if (t->named) { /*  the named store — own keys
             * answer first, shadowing the internal-slot palette (a
             * defineProperty(ta, "length") shadow must win) and the
             * kind-prototype chain */
            MValue* nslot = m_object_find(t->named, m_ptr_value(name));
            if (nslot) return *nslot;
            MAccessor* nacc = m_object_find_accessor(t->named,
                                                     m_ptr_value(name));
            if (nacc)
                return nacc->get != M_UNDEFINED
                           ? m_call_value(vm, nacc->get, receiver, NULL, 0)
                           : M_UNDEFINED;
        }
        if (carrier_wire_present(obj))
            return get_prop_walk(vm, receiver, obj, name);
        { MValue v; if (kind_proto_get(vm, obj, kind_proto_obj(vm, m_ta_kind_name(t->elemKind)), name, &v)) return v; }
        if (name_is(name, "length"))
            return m_number_value((double)t->length);
        if (name_is(name, "byteLength"))
            return m_number_value((double)t->length *
                                  (double)m_ta_kind_size(t->elemKind));
        if (name_is(name, "byteOffset"))
            return m_number_value((double)t->byteOffset);
        if (name_is(name, "BYTES_PER_ELEMENT"))
            return m_number_value((double)m_ta_kind_size(t->elemKind));
        if (name_is(name, "buffer"))
            return m_arraybuffer_value(t->buf);
        { MValue c = ta_canonical_get(vm, t, name);
          if (c != M_HOLE) return c; } /* the exotic integer-index arm —
            canonical keys never walk the prototype chain (spec) */
        { MValue v;
          if (kind_proto_get(vm, obj, ta_shared_proto(vm), name, &v))
              return v; }
        if (name_is(name, "constructor"))
            return prim_constructor(vm, m_ta_kind_name(t->elemKind));
        /* canonical-but-absent keys answered above (undefined, no
         * chain — spec 10.4.5.5); the walk serves the rest, incl. the
         * per-instance retarget and its chain */
        { double n; if (!m_is_canonical_numeric(m_ptr_value(name), &n))
            return get_prop_walk(vm, receiver, obj, name); }
        return M_UNDEFINED;
    }
    if (m_is_dataview(obj)) {
        MDataView* d = m_as_dataview(obj);
        if (d->named) { /*  the named store — own keys
             * answer first, shadowing the internal-slot palette (a
             * defineProperty(ta, "length") shadow must win) and the
             * kind-prototype chain */
            MValue* nslot = m_object_find(d->named, m_ptr_value(name));
            if (nslot) return *nslot;
            MAccessor* nacc = m_object_find_accessor(d->named,
                                                     m_ptr_value(name));
            if (nacc)
                return nacc->get != M_UNDEFINED
                           ? m_call_value(vm, nacc->get, receiver, NULL, 0)
                           : M_UNDEFINED;
        }
        if (carrier_wire_present(obj))
            return get_prop_walk(vm, receiver, obj, name);
        { MValue v; if (kind_proto_get(vm, obj, kind_proto_obj(vm, "DataView"), name, &v)) return v; }
        if (name_is(name, "byteLength"))
            return m_number_value((double)d->byteLength);
        if (name_is(name, "byteOffset"))
            return m_number_value((double)d->byteOffset);
        if (name_is(name, "buffer"))
            return m_arraybuffer_value(d->buf);
        if (name_is(name, "constructor"))
            return prim_constructor(vm, "DataView");
        /* the per-instance retarget and its chain (every hop kind) */
        return get_prop_walk(vm, receiver, obj, name);
    }
    /* dates are ordinary objects now — member reads route
     * through the plain-object arm; the methods resolve through the
     * Date.prototype methods object this row mints */
    if (m_is_set(obj)) {
        MSet* st = m_as_set(obj);
        if (st->protoV != M_UNDEFINED)
            /* the runtime wire — it shadows the entire intrinsic
             * facets (a null wire leaves .add/.size/.has unreadable,
             * node-true) */
            return get_prop_walk(vm, receiver, obj, name);
        if (st->weak) {
            /* WeakSet: has/add/delete only — no size, no clear, no
             * iteration surface (spec) */
        { MValue v; if (kind_proto_get(vm, obj, kind_proto_obj(vm, "WeakSet"), name, &v)) return v; }
            if (name_is(name, "constructor"))
                return prim_constructor(vm, "WeakSet");
            return M_UNDEFINED;
        }
        /* "size" is the spec face; "length" is the container-view the
         * for-of desugar reads (documented deviation #15) */
        if (name_is(name, "size") || name_is(name, "length"))
            return m_number_value((double)m_set_len(st));
        { MValue v; if (kind_proto_get(vm, obj, kind_proto_obj(vm, "Set"), name, &v)) return v; }
        if (name_is(name, "constructor"))
            return prim_constructor(vm, "Set");
        return get_prop_walk(vm, receiver, obj, name);
    }
    if (m_is_number(obj)) {
        /* number receivers: the claimed prototype surface (toString(radix)
         * rides MREG_NUMBER_METHODS) */
        { MValue v; if (kind_proto_get(vm, obj, kind_proto_obj(vm, "Number"), name, &v)) return v; }
        if (name_is(name, "constructor"))
            return prim_constructor(vm, "Number");
        return M_UNDEFINED;
    }
    if (m_is_bool(obj)) {
        /* boolean receivers: false.toString() must name the claimed
         * prototype surface, mirroring the number arm */
        { MValue v; if (kind_proto_get(vm, obj, kind_proto_obj(vm, "Boolean"), name, &v)) return v; }
        if (name_is(name, "constructor"))
            return prim_constructor(vm, "Boolean");
        return M_UNDEFINED;
    }
    require_obj_readable(vm, obj, name);
    return M_UNDEFINED; /* no boxed props for other primitives yet */
}

void set_prop_recv(VM* vm, MValue receiver, MValue obj, MString* name, MValue val,
                    uint8_t forceAttrs) {
    if (m_is_obj(obj)) {
        MObject* o = m_as_obj(obj);
        /* the intrinsic __proto__ setter face is real — an own
         * accessor on %Object.prototype%; the inherited-accessor
         * walk below fires it with the receiver (an own data/accessor slot
         * shadows it per spec). Primitives stay silently ignored (the
         * native setter's law) */
        /* an own data prop shadows an inherited accessor — spec
         * OrdinarySet: own descriptor wins over the prototype chain
         * (the coerce-family rows pin instance redefine + plain assign).
         * This must run before the inherited-accessor walk below. */
        {
            MValue* ownData = m_object_find(o, m_ptr_value(name));
            if (ownData) {
                int isAcc;
                uint8_t at = m_object_own_attrs(o, m_ptr_value(name), &isAcc);
                if (!(at & MP_WRITABLE))
                    m_throw_named(vm, "TypeError",
                                  "Cannot assign to read only property '%s' "
                                  "of object '#<Object>'",
                                  m_str_utf8dup(name));
                *ownData = val; /* OrdinarySet: attributes unchanged */
                return;
            }
        }
        /* the String exotic's own records (length + 0..len−1) are
         * synthesized, never physical — OrdinarySet on one is a
         * descriptor failure: strict-universe TypeError (node byte-for-
         * byte). Index keys beyond len and ordinary names mint as usual;
         * an own record minted by defineProperty shadows the synthesis
         * (it is located by the check above) */
        if (!forceAttrs) {
            MValue* primSlot = m_object_find(o, m_ptr_value(m_wrapper_prim_key()));
            MValue* primStr = (primSlot && m_is_string(*primSlot)) ? primSlot : NULL;
            if (primStr) {
                MString* sw = m_as_string(*primStr);
                if (name_is(name, "length"))
                    m_throw_named(vm, "TypeError",
                                  "Cannot assign to read only property 'length' "
                                  "of object '[object String]'");
                uint32_t six;
                if (m_key_to_index(m_ptr_value(name), &six) != 0 &&
                    six < sw->len)
                    m_throw_named(vm, "TypeError",
                                  "Cannot assign to read only property '%s' "
                                  "of object '[object String]'",
                                  m_str_utf8dup(name));
            }
        }
        /* own accessor: the setter runs; mikro is a strict universe
         * (module semantics), so an absent setter throws TypeError —
         * node strict agrees byte-for-byte; node sloppy silently
         * ignores (a mode the profile does not carry) */
        MAccessor* own = m_object_find_accessor(o, m_ptr_value(name));
        if (own) {
            if (own->set != M_UNDEFINED) {
                MValue argv[1] = {val};
                m_call_value(vm, own->set, receiver, argv, 1);
                return;
            }
            {
                char tag[96];
                render_ordinary_set_blocker(obj, tag, sizeof tag);
                m_throw_named(vm, "TypeError",
                              "Cannot set property %s of %s which "
                              "has only a getter",
                              m_str_utf8dup(name), tag);
            }
        }
        /* inherited accessor (base class setter): spec OrdinarySet;
         * an absent inherited setter throws in the strict universe too */
        MValue pcur = m_next_proto_value(vm, obj);
        for (int pd = 0;
             pcur != M_NULL && pcur != M_UNDEFINED && pd < 64;
             pd++, pcur = m_next_proto_value(vm, pcur)) {
            MObject* p;
            if (m_is_fn(pcur)) {
                FnProp* q = fnprops_find(m_as_fn(pcur));
                if (!q || !q->props) continue; /* fn with no surface: keep hopping */
                p = q->props;
            } else if (m_is_arr(pcur)) {
                int h = proto_hop_arr_set(vm, receiver, m_as_arr(pcur),
                                          m_ptr_value(name), val);
                if (h == 1) return;
                if (h == 2) break;
                continue;
            } else {
                if (!chain_hop_records(pcur, &p)) continue;
            }
            MAccessor* inh = m_object_find_accessor(p, m_ptr_value(name));
            if (inh) {
                    if (inh->set != M_UNDEFINED) {
                    MValue argv[1] = {val};
                    m_call_value(vm, inh->set, receiver, argv, 1);
                    return;
                }
                char tag[96];
                render_ordinary_set_blocker(pcur, tag, sizeof tag);
                m_throw_named(vm, "TypeError",
                              "Cannot set property %s of %s which "
                              "has only a getter",
                              m_str_utf8dup(name), tag);
            }
            MValue* slot = m_object_find(p, m_ptr_value(name));
            if (slot) {
                /* the descriptor tier: an inherited
                 * non-writable data prop blocks the shadow — spec
                 * OrdinarySet; the blocking object is rendered
                 * (plain hops: #<Ctor>, pinned by the battery) */
                int ia;
                uint8_t at = m_object_own_attrs(p, m_ptr_value(name), &ia);
                if (!ia && !(at & MP_WRITABLE)) {
                    char btag[96];
                    render_ordinary_set_blocker(pcur, btag, sizeof btag);
                    m_throw_named(vm, "TypeError",
                                  "Cannot assign to read only property "
                                  "'%s' of object '%s'",
                                  m_str_utf8dup(name), btag);
                }
                break; /* inherited writable data: own shadow wins */
            }
        }
        if (!o->extensible && !m_object_find(o, m_ptr_value(name)))
            m_throw_named(vm, "TypeError",
                          "Cannot add property %s, object is not "
                          "extensible", m_str_utf8dup(name)); /* V8: unquoted */
        m_object_set(o, m_ptr_value(name), val); /* a fresh W|E|C slot */
        if (forceAttrs) m_object_set_attrs(o, m_ptr_value(name), forceAttrs);
        return;
    }
    if (m_is_fn(obj)) {
        /* restricted-properties law (set side): every function value
         * throws TypeError on 'caller'/'arguments' write — node's exact
         * spec text */
        if (name_is(name, "caller") || name_is(name, "arguments"))
            m_throw_named(vm, "TypeError",
                "'caller', 'callee', and 'arguments' properties may not "
                "be accessed on strict mode functions or the arguments "
                "objects for calls to them");
        /* plain (non-class) `f.prototype = x` goes to the prototype
         * registry — the props side-object would hide it from
         * construction and instanceof. Own-static FnProp records
         * (`F.foo = 1`, no class snapshot) do not own the name either;
         * only a record with a class/native prototype snapshot does */
        {
            FnProp* ep = fnprops_find(m_as_fn(obj));
            if (name_is(name, "prototype") && !(ep && ep->proto)) {
                PlainProto* pp = plain_proto_find(m_as_fn(obj));
                if (!pp) {
                    if (sPlainProtoCount >= 4096)
                        m_fatal("too many function prototypes (profile bound)");
                    sPlainProtos[sPlainProtoCount++] =
                        (PlainProto){m_as_fn(obj), val, M_UNDEFINED, 1};
                } else {
                    pp->value = val;
                    pp->assigned = 1;
                }
                return;
            }
        }
        /* the intrinsic length/name own-descriptor law: mikro's closure
         * intrinsics are non-writable ({w:false,e:false,c:true},
         * configurable) — a plain assignment to one throws in the strict
         * universe (spec OrdinarySet with a non-writable data descriptor,
         * node-true; node sloppy silently drops). An own record planted
         * by defineProperty governs from then on — the hasOwn attrs
         * check below decides (spec: configurable records redefine
         * freely) */
        /* the engine's own DefineOwnProperty (class statics carry
         * forceAttrs W|C) must bypass the strict-universe throw —
         * only plain user-land assignments of name/length refuse */
        if (!forceAttrs && (name_is(name, "length") || name_is(name, "name"))) {
            FnProp* q = fnprops_find(m_as_fn(obj));
            MValue* ownRec = (q && q->props)
                ? m_object_find(q->props, m_ptr_value(name)) : NULL;
            if (!ownRec)
                m_throw_named(vm, "TypeError",
                              "Cannot assign to read only property '%s' "
                              "of function '%s'",
                              m_str_utf8dup(name),
                              m_str_utf8dup(m_value_string(obj)));
            /* the tombstone (spec delete of the intrinsic) turns into a
             * fresh ordinary record — writable, enumerable,
             * configurable (spec CreateDataProperty post-delete) */
            int isAccR;
            uint8_t atR = m_object_own_attrs(q->props, m_ptr_value(name),
                                             &isAccR);
            if (!isAccR && atR == MP_PROTO_SLOT)
                m_object_set_attrs(q->props, m_ptr_value(name),
                                   MP_WRITABLE | MP_ENUMERABLE |
                                   MP_CONFIGURABLE);
        }
        /* statics on classes (and any other function property write)
         * attach a side-object per function; an accessor pair installed
         * there intercepts first — the setter receives the write, and a
         * getter-only pair stays silent (spec [[Set]]) */
        FnProp* p = m_fnprops_attach(vm, m_as_fn(obj));
        if (!p->props) p->props = m_object_new();
        MAccessor* sacc = m_object_find_accessor(p->props, m_ptr_value(name));
        if (sacc) {
            if (sacc->set != M_UNDEFINED) {
                MValue argv1[1] = {val};
                m_call_value(vm, sacc->set, receiver, argv1, 1);
            }
            return;
        }
        /* the spec OrdinarySet chain walk (9.1.9.2): an accessor
         * pair found on the fn's [[Prototype]] chain fires with the
         * receiver — the own-mint must not shadow it (ES5 Attributes
         * Function.prototype's own accessor governs
         * bound fns too); a getter-only pair swallows the write,
         * mirroring the own-side law above. An own data record on the
         * receiver wins over any chain accessor (OrdinarySet order) */
        {
            int ownData = p->props && m_object_find(p->props,
                                                    m_ptr_value(name)) != NULL;
            /* the engine's DefineOwnProperty (class statics carry
             * forceAttrs W|C) must bypass the OrdinarySet chain walk —
             * it defines or replaces the own record, never firing an
             * inherited accessor */
            if (ownData || forceAttrs) goto integrity;
        }
        {
            MValue cur = m_next_proto_value(vm, obj);
            for (int d = 0; d < 8 && cur != M_NULL &&
                             cur != M_UNDEFINED; d++) {
                MAccessor* cacc = NULL;
                if (m_is_obj(cur))
                    cacc = m_object_find_accessor(m_as_obj(cur),
                                                  m_ptr_value(name));
                else if (m_is_fn(cur)) {
                    FnProp* cp = fnprops_find(m_as_fn(cur));
                    if (cp && cp->props)
                        cacc = m_object_find_accessor(cp->props,
                                                      m_ptr_value(name));
                } else break;
                if (cacc) {
                    if (cacc->set != M_UNDEFINED) {
                        MValue argv1[1] = {val};
                        m_call_value(vm, cacc->set, receiver, argv1, 1);
                    }
                    return;
                }
                cur = m_next_proto_value(vm, cur);
            }
        }
        integrity:;
        /* the integrity level polices fn statics like object props */
        {
            MValue k2 = m_ptr_value(name);
            int hasOwn = m_object_find(p->props, k2) != NULL;
            if (!hasOwn && m_fn_integrity(m_as_fn(obj)))
                m_throw_named(vm, "TypeError",
                              "Cannot add property %s, object is not "
                              "extensible", m_str_utf8dup(name));
            if (hasOwn) {
                int isAcc2;
                uint8_t at2 = m_object_own_attrs(p->props, k2, &isAcc2);
                if (!(at2 & MP_WRITABLE))
                    /* V8 names the function's source text; the profile
                     * retains none (deviation 4) — the inspect face is
                     * the stand-in */
                    m_throw_named(vm, "TypeError",
                                  "Cannot assign to read only property '%s' "
                                  "of function '%s'", m_str_utf8dup(name),
                                  m_str_utf8dup(m_value_string(obj)));
            }
        }
        m_object_set(p->props, m_ptr_value(name), val);
        if (forceAttrs) m_object_set_attrs(p->props, m_ptr_value(name), forceAttrs);
        return;
    }
    if (m_is_arr(obj)) {
        MArray* a = m_as_arr(obj);
        if (name_is(name, "length")) {
            double d = m_to_number_value(vm, val);
            if (isnan(d) || d < 0 || d != trunc(d))
                m_throw_named(vm, "RangeError", "Invalid array length");
            if (d >= (double)ARRAY_MAX_LEN)
                m_throw_named(vm, "RangeError",
                              "array length exceeds slice ceiling");
            if (a->lenRO)
                m_throw_named(vm, "TypeError",
                              "Cannot assign to read only property "
                              "'length' of object '[object Array]'");
            if ((uint32_t)d < a->len && a->idxAttrs) {
                /* spec: shrinking deletes from the top; a sealed (non-
                 * configurable) element refuses with node's message —
                 * an accessor-without-value record is a real own
                 * element even at a hole */
                for (uint32_t k = a->len; k > (uint32_t)d; k--) {
                    int isAccK;
                    char kb[16];
                    snprintf(kb, sizeof kb, "%u", k - 1);
                    MValue kv = m_ptr_value(m_string_ascii(kb));
                    if (!m_object_find(a->idxAttrs, kv) &&
                        !m_object_find_accessor(a->idxAttrs, kv))
                        continue;
                    uint8_t at = m_object_own_attrs(a->idxAttrs, kv,
                                                    &isAccK);
                    if (!(at & MP_CONFIGURABLE))
                        m_throw_named(vm, "TypeError",
                                      "Cannot delete property '%s' of "
                                      "[object Array]", kb);
                }
            }
            m_array_resize(a, (uint32_t)d);
            return;
        }
        uint32_t idx;
        if (m_key_to_index(m_ptr_value(name), &idx)) {
            if (idx >= ARRAY_MAX_LEN)
                arr_ceiling_or_integrity(vm, a, idx);
            if (!m_array_write_guard(vm, a, idx, val))
                m_array_set(a, idx, val);
            return;
        }
        array_named_set(vm, a, m_ptr_value(name), obj, val, forceAttrs);
        return;
    }
    if (m_is_promise(obj)) {
        /* the carrier named layer — OrdinarySet on the named store
         * (own descriptor wins; inherited accessors fire against the
         * promise receiver; writable inherited data shadows; the
         * extensible bit mirrors the face's seal) */
        carrier_named_set(vm, obj, m_ptr_value(name), receiver, val,
                          forceAttrs);
        return;
    }
    if (m_is_typedarray(obj)) {
        double n;
        if (m_is_canonical_numeric(m_ptr_value(name), &n)) {
            /* the integer-indexed exotic OrdinarySet (spec 10.4.5.6):
             * canonical numerics never reach the named layer — valid
             * in-bounds indices write through, everything else drops
             * silently (node probed: '1.5', '-0', '7', huge all drop) */
            MTypedArray* t = m_as_typedarray(obj);
            double ix = trunc(n);
            if (n == ix && !signbit(n) && ix < (double)t->length)
                m_ta_put(t, (uint32_t)ix, m_to_number_value(vm, val));
            return;
        }
        /* ordinary named/symbol Set on the carrier store —
         * own descriptor wins (accessor fires / read-only throws),
         * inherited accessors fire against the view receiver, inherited
         * non-writable data blocks the shadow */
        carrier_named_set(vm, obj, m_ptr_value(name), receiver, val,
                          forceAttrs);
        return;
    }
    if (m_is_arraybuffer(obj)) {
        /* ordinary named/symbol Set on the carrier store — the
         * intrinsic byteLength accessor (getter-only) is located by the
         * chain walk, with node's message */
        carrier_named_set(vm, obj, m_ptr_value(name), receiver, val,
                          forceAttrs);
        return;
    }
    if (m_is_dataview(obj)) {
        /* the intrinsic accessors are located by the carrier chain walk */
        carrier_named_set(vm, obj, m_ptr_value(name), receiver, val,
                          forceAttrs);
        return;
    }
    if (m_is_set(obj))
        m_throw_named(vm, "TypeError",
                      "Cannot create properties on a Set (Mikro profile)");
    if (m_is_map(obj))
        m_throw_named(vm, "TypeError",
                      "Cannot create properties on a Map (Mikro profile)");
    if (obj == M_UNDEFINED)
        m_throw_named(vm, "TypeError",
                      "Cannot set properties of undefined (setting '%s')",
                      m_str_utf8dup(name));
    if (obj == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot set properties of null (setting '%s')",
                      m_str_utf8dup(name));
    m_throw_named(vm, "TypeError",
                  "Cannot create property on primitive (strict mode)");
}

/* — the super-reference set (spec 10.1.9.2
 * OrdinarySetWithOwnDescriptor with the reference's base = proto(home)
 * and receiver = this): the found descriptor on the base chain governs
 * — an accessor pair fires with the receiver (a getter-only pair
 * refuses, strict universe), a non-writable data descriptor refuses —
 * and absent on the chain the define targets the receiver (an own
 * accessor there ends it, an own non-writable data record refuses,
 * otherwise CreateDataProperty on the receiver). mikro is a strict
 * universe: every `false` surfaces as a TypeError. */
void super_set_prop(VM* vm, MValue receiver, MValue base,
                           MString* name, MValue val,
                           uint8_t forceAttrs) {
    MValue key = m_ptr_value(name);
    if (base == M_NULL || base == M_UNDEFINED)
        /* spec GetSuperBase with a null home chain: the reference's
         * base is null — PutValue refuses (node's exact text) */
        m_throw_named(vm, "TypeError",
                      "Cannot set properties of null (setting '%s')",
                      m_str_utf8dup(name));
    /* __proto__ through a super reference retargets the receiver —
     * the base-side chain normally carries Object.prototype's
     * intrinsic __proto__ accessor (mikro models it in the setter, not
     * as a record), which fires with the receiver as `this`. A user
     * record shadowing __proto__ anywhere on the chain governs
     * instead — fall through to the walk for those. */
    if (name_is(name, "__proto__")) {
        int shadowed = 0;
        for (MValue cur = base;;) {
            if (m_is_obj(cur)) {
                MObject* o = m_as_obj(cur);
                if (m_object_find(o, key) || m_object_find_accessor(o, key)) {
                    shadowed = 1;
                    break;
                }
                cur = o->proto ? m_obj_value(o->proto) : M_NULL;
                if (cur == M_NULL) break;
                continue;
            }
            if (m_is_fn(cur)) {
                FnProp* p = fnprops_find(m_as_fn(cur));
                if (p && p->props &&
                    (m_object_find(p->props, key) ||
                     m_object_find_accessor(p->props, key))) {
                    shadowed = 1;
                    break;
                }
                MValue fp = p ? p->dynParent : M_UNDEFINED;
                if (fp == M_UNDEFINED) fp = p ? p->fnProto : M_UNDEFINED;
                if (fp == M_NULL) break;
                if (fp == M_UNDEFINED && vm->fnStratumFP)
                    fp = m_fn_value(vm->fnStratumFP);
                if (!m_is_fn(fp)) break;
                cur = fp;
                continue;
            }
            break;
        }
        if (!shadowed) {
            /* the intrinsic on the receiver — same rules as the
             * obj==receiver write (retarget, same-value no-op, the
             * extensibility gates, fn-valued stores as own slots) */
            set_prop_recv(vm, receiver, receiver, name, val,
                          forceAttrs);
            return;
        }
    }
    /* 1. an accessor pair anywhere up the chain fires with the
     * receiver; a non-writable data record blocks. The walk covers
     * MObjects (and MFn links via their FnProp props side-tables plus
     * the intrinsic owns name/length/prototype — all non-writable). */
    for (MValue cur = base;;) {
        if (m_is_obj(cur)) {
            MObject* o = m_as_obj(cur);
            MAccessor* acc = m_object_find_accessor(o, key);
            if (acc) {
                if (acc->set != M_UNDEFINED) {
                    MValue argv1[1] = {val};
                    m_call_value(vm, acc->set, receiver, argv1, 1);
                    return;
                }
                m_throw_named(vm, "TypeError",
                              "Cannot set property %s of #<Object> which "
                              "has only a getter",
                              m_str_utf8dup(name));
            }
            if (m_object_find(o, key)) {
                int ia;
                uint8_t at = m_object_own_attrs(o, key, &ia);
                if (!ia && !(at & MP_WRITABLE))
                    m_throw_named(vm, "TypeError",
                                  "Cannot assign to read only property "
                                  "'%s' of object (Mikro profile)",
                                  m_str_utf8dup(name));
                break; /* writable data on the chain: the receiver governs */
            }
            cur = o->proto ? m_obj_value(o->proto) : M_NULL;
            if (cur == M_NULL) break;
            continue;
        }
        if (m_is_fn(cur)) {
            /* the intrinsic owns: spec functions carry name/length/
             * caller/arguments as non-writable poison data (and
             * prototype when IsConstructor) — the hop's non-writable
             * record blocks the define (whatever the receiver carries) */
            MFn* cf = m_as_fn(cur);
            int owns;
            if (name_is(name, "prototype"))
                owns = fn_hop_owns_proto_slot(vm, cf);
            else
                owns = name_is(name, "name") || name_is(name, "length") ||
                       name_is(name, "caller") || name_is(name, "arguments");
            if (owns)
                m_throw_named(vm, "TypeError",
                              "Cannot assign to read only property '%s' "
                              "(Mikro profile)",
                              m_str_utf8dup(name));
            FnProp* p = fnprops_find(m_as_fn(cur));
            if (p && p->props) {
                MAccessor* acc = m_object_find_accessor(p->props, key);
                if (acc) {
                    if (acc->set != M_UNDEFINED) {
                        MValue argv1[1] = {val};
                        m_call_value(vm, acc->set, receiver, argv1, 1);
                        return;
                    }
                    m_throw_named(vm, "TypeError",
                                  "Cannot set property %s of function which "
                                  "has only a getter",
                                  m_str_utf8dup(name));
                }
                if (m_object_find(p->props, key)) {
                    int ia;
                    uint8_t at = m_object_own_attrs(p->props, key, &ia);
                    if (!ia && !(at & MP_WRITABLE))
                        m_throw_named(vm, "TypeError",
                                      "Cannot assign to read only property "
                                      "'%s' of function (Mikro profile)",
                                      m_str_utf8dup(name));
                    break; /* writable own static: the receiver governs */
                }
            }
            MValue fp = p ? p->dynParent : M_UNDEFINED;
            if (fp == M_UNDEFINED) fp = p ? p->fnProto : M_UNDEFINED;
            if (fp == M_NULL) break;
            if (fp == M_UNDEFINED && vm->fnStratumFP)
                fp = m_fn_value(vm->fnStratumFP);
            if (!m_is_fn(fp) && !m_is_obj(fp)) break; /* chain end: the receiver governs */
            cur = fp;
            continue;
        }
        /* a non-object/non-fn chain link (a prototype-swapped literal
         * home can land on any family — arrays, sets, …): the family
         * machinery ordinary sets through is not applicable through a
         * super reference; refuse loudly */
        m_throw_named(vm, "TypeError",
                      "Cannot set property '%s' through a super "
                      "reference on this base (Mikro profile)",
                      m_str_utf8dup(name));
    }
    /* 2. define on the receiver (spec steps 2b–2e) */
    if (m_is_fn(receiver)) {
        FnProp* p = m_fnprops_attach(vm, m_as_fn(receiver));
        if (!p->props) p->props = m_object_new();
        if (m_object_find_accessor(p->props, key))
            /* spec 2d-1: the receiver's accessor ends it (false) */
            m_throw_named(vm, "TypeError",
                          "Cannot redefine property '%s' (Mikro profile)",
                          m_str_utf8dup(name));
        MValue* rSlot = m_object_find(p->props, key);
        if (rSlot) {
            int ia;
            uint8_t at = m_object_own_attrs(p->props, key, &ia);
            if (!(at & MP_WRITABLE))
                m_throw_named(vm, "TypeError",
                              "Cannot assign to read only property '%s' "
                              "of function (Mikro profile)",
                              m_str_utf8dup(name));
            *rSlot = val;
            return;
        }
        if (m_fn_integrity(m_as_fn(receiver)))
            m_throw_named(vm, "TypeError",
                          "Cannot add property %s, object is not extensible",
                          m_str_utf8dup(name));
        m_object_set(p->props, key, val);
        if (forceAttrs) m_object_set_attrs(p->props, key, forceAttrs);
        return;
    }
    if (!m_is_obj(receiver))
        /* spec 2b: Receiver is not an Object — strict universe, the
         * false surfaces as a TypeError */
        m_throw_named(vm, "TypeError",
                      "Cannot assign to read only property '%s' of %s "
                      "(Mikro profile)",
                      m_str_utf8dup(name),
                      m_is_number(receiver) ? "number"
                      : m_is_bool(receiver) ? "boolean"
                      : m_is_string(receiver) ? "string"
                      : m_is_sym(receiver) ? "symbol"
                      : "value");
    MObject* r = m_as_obj(receiver);
    if (m_object_find_accessor(r, key))
        /* spec 2d-1: the receiver's accessor ends it (false) */
        m_throw_named(vm, "TypeError",
                      "Cannot redefine property '%s' (Mikro profile)",
                      m_str_utf8dup(name));
    MValue* rSlot = m_object_find(r, key);
    if (rSlot) {
        int ia;
        uint8_t at = m_object_own_attrs(r, key, &ia);
        if (!(at & MP_WRITABLE))
            m_throw_named(vm, "TypeError",
                          "Cannot assign to read only property '%s' of "
                          "object (Mikro profile)",
                          m_str_utf8dup(name));
        *rSlot = val; /* OrdinarySet: value only, attributes unchanged */
        return;
    }
    if (!r->extensible)
        m_throw_named(vm, "TypeError",
                      "Cannot add property %s, object is not extensible",
                      m_str_utf8dup(name)); /* V8: unquoted */
    m_object_set(r, key, val); /* a fresh W|E|C slot (CreateDataProperty) */
    if (forceAttrs) m_object_set_attrs(r, key, forceAttrs);
}

MValue get_index_recv(VM* vm, MValue receiver, MValue obj, MValue key) {
    if (m_is_sym(key)) return symbol_get_recv(vm, receiver, obj, key);
    (void)vm;
    if (m_is_buffer(obj)) {
        MBuffer* b = m_as_buffer(obj);
        uint32_t i;
        if (m_key_to_index(key, &i)) {
            if (i < b->data->len) return m_number_value((double)(uint8_t)b->data->units[i]);
            return M_UNDEFINED;
        }
        { MValue ks = m_key_to_string(vm, key);
        if (m_is_sym(ks))
            return symbol_get_recv(vm, receiver, obj, ks);
        return get_prop_recv(vm, receiver, obj, m_as_string(ks)); }
    }
    if (m_is_typedarray(obj)) {
        MTypedArray* t = m_as_typedarray(obj);
        /* number keys ride ToPropertyKey first (-0 -> "0", 1.1 -> "1.1"):
         * the string arms carry the exotic law */
        if (m_is_number(key))
            return get_prop_recv(vm, receiver, obj, m_as_string(m_ptr_value(m_value_string(key))));
        if (m_is_string(key)) {
            MValue c = ta_canonical_get(vm, t, m_as_string(key));
            if (c != M_HOLE) return c;
        }
        { MValue ks = m_key_to_string(vm, key);
        if (m_is_sym(ks))
            return symbol_get_recv(vm, receiver, obj, ks);
        return get_prop_recv(vm, receiver, obj, m_as_string(ks)); }
    }
    if (m_is_arraybuffer(obj) || m_is_dataview(obj)) {
        /* bracket reads see the full law: named layer first, then the
         * family chain, then the internal palette (get_prop_recv) */
        { MValue ks = m_key_to_string(vm, key);
        if (m_is_sym(ks))
            return symbol_get_recv(vm, receiver, obj, ks);
        return get_prop_recv(vm, receiver, obj, m_as_string(ks)); }
    }
    if (m_is_arr(obj)) {
        uint32_t i;
        if (m_key_to_index(key, &i)) {
            MValue got;
            if (array_index_accessor_get(vm, receiver, m_as_arr(obj), i, &got))
                return got;
            MArray* ar_ = m_as_arr(obj);
            if (i < ar_->len && ar_->items[i] != M_HOLE)
                return ar_->items[i];
            /* spec OrdinaryGet: an absent own index walks the
             * prototype chain — the per-instance override first
             * (setPrototypeOf on the receiver), then Array.prototype;
             * inherited accessors fire against the original receiver */
            {
                MValue hop;
                if (m_proto_chain_index_get(vm, obj, i, &hop))
                    return hop;
            }
            return M_UNDEFINED;
        }
        { MValue ks = m_key_to_string(vm, key);
        if (m_is_sym(ks))
            return symbol_get_recv(vm, receiver, obj, ks);
        return get_prop_recv(vm, receiver, obj, m_as_string(ks)); }
    }
    if (m_is_promise(obj)) {
        /* bracket reads see the full law: named layer first, then the
         * kind chain, then the retarget and its chain (a promise face
         * carries user props and proto-index keys like any object) */
        { MValue ks = m_key_to_string(vm, key);
        if (m_is_sym(ks))
            return symbol_get_recv(vm, receiver, obj, ks);
        return get_prop_recv(vm, receiver, obj, m_as_string(ks)); }
    }
    if (m_is_set(obj)) {
        if (m_as_set(obj)->protoV != M_UNDEFINED) {
            /* the runtime wire owns the index lane too —
             * the ordinary [[Get]] walk applies */
            MValue ks = m_key_to_string(vm, key);
            if (m_is_sym(ks))
                return symbol_get_recv(vm, receiver, obj, ks);
            return get_prop_recv(vm, receiver, obj, m_as_string(ks));
        }
        uint32_t i;
        if (m_key_to_index(key, &i)) return m_set_at(m_as_set(obj), i);
        return M_UNDEFINED;
    }
    if (m_is_map(obj)) {
        /* bare for-of over a map yields [k, v] entries, per spec */
        if (m_as_map(obj)->protoV != M_UNDEFINED) {
            MValue ks = m_key_to_string(vm, key);
            if (m_is_sym(ks))
                return symbol_get_recv(vm, receiver, obj, ks);
            return get_prop_recv(vm, receiver, obj, m_as_string(ks));
        }
        uint32_t i;
        if (m_key_to_index(key, &i)) {
            MMap* mp = m_as_map(obj);
            if (i >= mp->len) return M_UNDEFINED;
            MArray* pair = m_array_new();
            m_array_set(pair, 0, mp->keys[i]);
            m_array_set(pair, 1, mp->vals[i]);
            return m_arr_value(pair);
        }
        return M_UNDEFINED;
    }
    if (m_is_obj(obj)) {
        /* spec: bracket reads see the full prototype chain — `a['k']` is
         * `a.k`. get_prop walks the chain and serves the flat-model
         * helpers */
        { MValue ks = m_key_to_string(vm, key);
        if (m_is_sym(ks))
            return symbol_get_recv(vm, receiver, obj, ks);
        return get_prop_recv(vm, receiver, obj, m_as_string(ks)); }
    }
    if (m_is_fn(obj)) {
        /* function receivers (class statics via computed keys, bound-value
         * lookups) share get_prop's fn arm */
        { MValue ks = m_key_to_string(vm, key);
        if (m_is_sym(ks))
            return symbol_get_recv(vm, receiver, obj, ks);
        return get_prop_recv(vm, receiver, obj, m_as_string(ks)); }
    }
    if (m_is_string(obj)) {
        uint32_t i;
        if (m_key_to_index(key, &i)) {
            MString* s = m_as_string(obj);
            if (i < s->len) {
                /* code-unit read per spec (the index counts units) */
                return m_ptr_value(m_string_units(s->units + i, 1));
            }
            return M_UNDEFINED;
        }
        { MValue ks = m_key_to_string(vm, key);
        if (m_is_sym(ks))
            return symbol_get_recv(vm, receiver, obj, ks);
        return get_prop_recv(vm, receiver, obj, m_as_string(ks)); }
    }
    /* primitive receivers (number/boolean): bracket and dot access must
     * resolve identically — (1)["toFixed"] is (1).toFixed */
    if (m_is_number(obj) || m_is_bool(obj))
        { MValue ks = m_key_to_string(vm, key);
        if (m_is_sym(ks))
            return symbol_get_recv(vm, receiver, obj, ks);
        return get_prop_recv(vm, receiver, obj, m_as_string(ks)); }
    if (m_is_sym(key) && obj == M_UNDEFINED)
        m_throw_named(vm, "TypeError",
                      "Cannot read properties of undefined (reading '%s')",
                      symbol_render(key));
    if (m_is_sym(key) && obj == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot read properties of null (reading '%s')",
                      symbol_render(key));
    /* spec GetValue order: the base's unreadability throws before the
     * key's ToPropertyKey runs — never call user toString on a
     * null/undefined base. The message keeps mikro's pinned shape
     * (reading '<x>') via the VM-free stringer — for ordinary reads,
     * symbols included */
    if (obj == M_UNDEFINED || obj == M_NULL) {
        if (m_is_sym(key))
            require_obj_readable(vm, obj, m_string_ascii(symbol_render(key)));
        else
            require_obj_readable(vm, obj, m_value_string(key));
        /* require_obj_readable throws; nothing falls through */
        return M_UNDEFINED;
    }
    {
        MValue ck = m_key_to_string(vm, key);
        if (m_is_sym(ck))
            require_obj_readable(vm, obj, m_string_ascii(symbol_render(ck)));
        else
            require_obj_readable(vm, obj, m_as_string(ck));
    }
    return M_UNDEFINED;
}

MValue symbol_get_recv(VM* vm, MValue receiver, MValue obj, MValue key) {
    if (m_is_obj(obj)) {
        /* the walk starts at the receiver: own records answer
         * first; a marked own __proto__ slot (the runtime
         * retarget) shadows the intrinsic chain entirely */
        return symbol_value_walk(vm, receiver, obj, key);
    }
    if (m_is_arr(obj)) {
        MArray* a = m_as_arr(obj);
        if (a->named) { /* the named layer — own reads */
            MValue* slot = m_object_find(a->named, key);
            if (slot) return *slot;
            MAccessor* acc = m_object_find_accessor(a->named, key);
            if (acc)
                return acc->get != M_UNDEFINED
                           ? m_call_value(vm, acc->get, receiver, NULL, 0)
                           : M_UNDEFINED;
        }
    }
    /* arrays/strings/Sets/Maps: symbol reads consult the family's
     * methods table (the @@iterator surface) */
    if (m_is_arr(obj) || m_is_string(obj) ||
        (m_is_set(obj) && !m_as_set(obj)->weak) ||
        (m_is_map(obj) && !m_as_map(obj)->weak)) {
        /* a per-instance override opens the symbol walk too;
         * a runtime wire (any Object or null) shadows the whole
         * intrinsic symbol facet — null leaves nothing readable */
        {
            MValue wire = M_UNDEFINED;
            if (m_is_set(obj) && m_as_set(obj)->protoV != M_UNDEFINED)
                wire = m_as_set(obj)->protoV;
            else if (m_is_map(obj) && m_as_map(obj)->protoV != M_UNDEFINED)
                wire = m_as_map(obj)->protoV;
            else if (m_is_arr(obj)) {
                MValue w2 = M_UNDEFINED;
                if (carrier_wire_value(m_as_arr(obj)->named, &w2))
                    wire = w2;
            }
            /* walk from the receiver itself: own records answer
             * first, then the runtime wire (or null) shadows the
             * intrinsic chain */
            if (wire != M_UNDEFINED)
                return symbol_value_walk(vm, receiver, obj, key);
        }
        MObject* ov = m_special_proto_override(obj);
        MObject* p = ov ? ov
            : m_is_arr(obj)
            ? family_methods_proto(vm, "Array")
            : m_is_string(obj) ? family_methods_proto(vm, "String")
            : m_is_set(obj) ? family_methods_proto(vm, "Set")
                            : family_methods_proto(vm, "Map");
        for (; p; p = p->proto) {
            MValue* slot = m_object_find(p, key);
            if (slot) return *slot;
            MAccessor* acc = m_object_find_accessor(p, key);
            if (acc) return acc->get != M_UNDEFINED
                ? m_call_value(vm, acc->get, receiver, NULL, 0)
                : M_UNDEFINED;
        }
        return M_UNDEFINED;
    }
    /* symbol primitives: the spec's GetMethod ToObject law — the
     * Symbol exotic's chain opens on %Symbol.prototype%; the well-known
     * @@toPrimitive etc. resolve there (node:
     * Symbol.prototype[Symbol.toPrimitive] is the intrinsic) */
    if (m_is_sym(obj)) {
        MObject* p = family_methods_proto(vm, "Symbol");
        for (; p; p = p->proto) {
            MValue* slot = m_object_find(p, key);
            if (slot) return *slot;
            MAccessor* acc = m_object_find_accessor(p, key);
            if (acc) return acc->get != M_UNDEFINED
                ? m_call_value(vm, acc->get, receiver, NULL, 0)
                : M_UNDEFINED;
        }
        return M_UNDEFINED;
    }
    /* number/boolean primitives box through their family protos for
     * symbol reads (the spec's GetMethod ToObject law — node:
     * Boolean.prototype[Symbol.iterator] serves `true[Symbol.iterator]()`).
     * Number/Boolean carry no own @@iterator; the walk covers user
     * patches and the proto chain regardless */
    if (m_is_number(obj) || m_is_bool(obj)) {
        MObject* p = family_methods_proto(vm,
            m_is_number(obj) ? "Number" : "Boolean");
        for (; p; p = p->proto) {
            MValue* slot = m_object_find(p, key);
            if (slot) return *slot;
            MAccessor* acc = m_object_find_accessor(p, key);
            if (acc) return acc->get != M_UNDEFINED
                ? m_call_value(vm, acc->get, receiver, NULL, 0)
                : M_UNDEFINED;
        }
        return M_UNDEFINED;
    }
    if (m_is_typedarray(obj) || m_is_arraybuffer(obj) ||
        m_is_dataview(obj)) {
        /* the named layer answers first (own symbols), then
         * the family chain walks (the @@iterator/toStringTag faces) */
        MObject* named = m_is_typedarray(obj) ? m_as_typedarray(obj)->named
                       : m_is_arraybuffer(obj) ? m_as_arraybuffer(obj)->named
                                               : m_as_dataview(obj)->named;
        if (named) {
            MValue* slot = m_object_find(named, key);
            if (slot) return *slot;
            MAccessor* acc = m_object_find_accessor(named, key);
            if (acc)
                return acc->get != M_UNDEFINED
                           ? m_call_value(vm, acc->get, receiver, NULL, 0)
                           : M_UNDEFINED;
        }
        /* the runtime wire shadows the intrinsic symbol facet —
         * an arraybuffer/dataview/typed-array wire answers before the
         * family chain walks */
        {
            MValue wire;
            if (carrier_wire_value(named, &wire))
                return symbol_value_walk(vm, receiver, wire, key);
        }
    }
    if (m_is_promise(obj)) {
        /* promise faces get the same shape as the other
         * carriers — own records on the carrier named layer, the
         * runtime wire shadowing the intrinsic facets, then the
         * intrinsic family chain (the @@toStringTag record lives
         * on %Promise.prototype% — node: p[Symbol.toStringTag] is
         * "Promise") */
        MObject* named = m_as_promise(obj)->named;
        if (named) {
            MValue* slot = m_object_find(named, key);
            if (slot) return *slot;
            MAccessor* acc = m_object_find_accessor(named, key);
            if (acc) return acc->get != M_UNDEFINED
                ? m_call_value(vm, acc->get, receiver, NULL, 0)
                : M_UNDEFINED;
        }
        MValue wire;
        if (carrier_wire_value(named, &wire))
            return symbol_value_walk(vm, receiver, wire, key);
        { MObject* p = family_methods_proto(vm, "Promise");
          for (; p; p = p->proto) {
              MValue* slot = m_object_find(p, key);
              if (slot) return *slot;
              MAccessor* acc = m_object_find_accessor(p, key);
              if (acc) return acc->get != M_UNDEFINED
                  ? m_call_value(vm, acc->get, receiver, NULL, 0)
                  : M_UNDEFINED;
          } }
        return M_UNDEFINED;
    }
    if (m_is_typedarray(obj)) {
        /* Symbol.iterator resolves to the same fn the planted
         * Int*Array.prototype values slot holds (the canonical shared
         * segment mint) — node: t[Symbol.iterator] === t.values()'s
         * identity family */
        static MValue iterSymTA = M_UNDEFINED;
        if (iterSymTA == M_UNDEFINED) {
            int gi = host_global_index("Symbol");
            MValue sv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
            if (m_is_fn(sv)) {
                FnProp* fp = fnprops_find(m_as_fn(sv));
                if (fp && fp->props) {
                    MValue sym = m_object_get(fp->props,
                        m_ptr_value(m_key_ascii("iterator")));
                    if (m_is_sym(sym)) iterSymTA = sym;
                }
            }
        }
        if (iterSymTA != M_UNDEFINED && key == iterSymTA) {
            /* the shared proto's own symbol record is the truth —
             * a deleted %TypedArray.prototype%[Symbol.iterator] reads
             * undefined (node-true) */
            MObject* sp = ta_shared_proto(vm);
            MValue* slot = sp ? m_object_find(sp, iterSymTA) : NULL;
            if (slot) return *slot;
            return M_UNDEFINED;
        }
        /* the family chain (kind proto -> the intrinsic's shared proto
         * -> Object.prototype): the @@toStringTag brand-check accessor
         * lives there — node: t[Symbol.toStringTag] is the kind's tag */
        {
            int gi = host_global_index(
                m_ta_kind_name(m_as_typedarray(obj)->elemKind));
            MValue gv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
            MObject* p = m_is_fn(gv) && fnprops_find(m_as_fn(gv)) &&
                             fnprops_find(m_as_fn(gv))->proto
                ? fnprops_find(m_as_fn(gv))->proto
                : NULL;
            for (; p; p = p->proto) {
                MAccessor* acc = m_object_find_accessor(p, key);
                if (acc) return acc->get != M_UNDEFINED
                    ? m_call_value(vm, acc->get, receiver, NULL, 0)
                    : M_UNDEFINED;
                MValue* slot = m_object_find(p, key);
                if (slot) return *slot;
            }
        }
        return M_UNDEFINED;
    }
    if (m_is_arraybuffer(obj) || m_is_dataview(obj)) {
        /* the @@toStringTag data props ride the family protos —
         * walk the chain for them (and anything else planted there) */
        MObject* p = family_methods_proto(vm, m_is_arraybuffer(obj)
                                                ? "ArrayBuffer" : "DataView");
        for (; p; p = p->proto) {
            MValue* slot = m_object_find(p, key);
            if (slot) return *slot;
            MAccessor* acc = m_object_find_accessor(p, key);
            if (acc) return acc->get != M_UNDEFINED
                ? m_call_value(vm, acc->get, receiver, NULL, 0)
                : M_UNDEFINED;
        }
        return M_UNDEFINED; /* no other symbol faces in the profile */
    }
    if (m_is_fn(obj)) {
        /* symbol statics ride the fnprops side-objects and inherit
         * through the extends chain (the fnProto link), mirroring the
         * string statics' read path; an absent link chains to
         * %Function.prototype% */
        {
            MValue curV = obj;
            for (int depth = 0; depth < 8; depth++) {
                if (m_is_obj(curV)) {
                    MObject* q = m_as_obj(curV);
                    MAccessor* acc = m_object_find_accessor(q, key);
                    if (acc)
                        return acc->get != M_UNDEFINED
                            ? m_call_value(vm, acc->get, receiver, NULL, 0)
                            : M_UNDEFINED;
                    MValue* slot = m_object_find(q, key);
                    if (slot) return *slot;
                    curV = m_next_proto_value(vm, curV);
                    if (curV == M_NULL || curV == M_UNDEFINED) break;
                    continue;
                }
                if (m_is_fn(curV)) {
                    FnProp* q = fnprops_find(m_as_fn(curV));
                    if (q && q->props) {
                        MAccessor* acc = m_object_find_accessor(q->props, key);
                        if (acc)
                            return acc->get != M_UNDEFINED
                                ? m_call_value(vm, acc->get, receiver, NULL, 0)
                                : M_UNDEFINED;
                        MValue* slot = m_object_find(q->props, key);
                        if (slot) return *slot;
                    }
                    curV = m_next_proto_value(vm, curV);
                    if (curV == M_NULL || curV == M_UNDEFINED) break;
                    continue;
                }
                break; /* a family link: out of the profile */
            }
        }
        return M_UNDEFINED; /* / the flat law: no other symbol faces */
    }
    if (obj == M_UNDEFINED)
        m_throw_named(vm, "TypeError",
                      "Cannot read properties of undefined (reading '%s')",
                      symbol_render(key));
    if (obj == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot read properties of null (reading '%s')",
                      symbol_render(key));
    return M_UNDEFINED; /* primitives carry no symbol-keyed faces */
}

void symbol_set_recv(VM* vm, MValue receiver, MValue obj, MValue key, MValue val,
                      uint8_t forceAttrs) {
    if (receiver == obj) {
        /* the fast path, byte-identical: own-record tier only */
        if (m_is_obj(obj)) {
            MObject* o = m_as_obj(obj);
            /* an own data prop shadows an inherited accessor — spec
             * OrdinarySet: own descriptor wins over the prototype chain
             * (the string arm runs the same law; this must precede the
             * inherited-accessor walk below, else an own non-writable
             * resident never reaches its descriptor check and the walk
             * re-fires the inherited pair — an infinite setter loop) */
            {
                MValue* ownData = m_object_find(o, key);
                if (ownData) {
                    int isAccD;
                    uint8_t at = m_object_own_attrs(o, key, &isAccD);
                    if (!isAccD && !(at & MP_WRITABLE) && !forceAttrs)
                        m_throw_named(vm, "TypeError",
                                      "Cannot assign to read only "
                                      "property %s of object "
                                      "'#<Object>'", symbol_render(key));
                    *ownData = val; /* OrdinarySet: attributes unchanged */
                    if (forceAttrs) m_object_set_attrs(o, key, forceAttrs);
                    return;
                }
            }
            /* spec OrdinarySet: an own accessor fires with the receiver
             * (mikro is a strict universe — an own accessor pair with no
             * setter throws TypeError, node strict agrees) */
            {
                MAccessor* acc = m_object_find_accessor(o, key);
                if (acc) {
                    if (acc->set != M_UNDEFINED) {
                        MValue argv1[1] = {val};
                        m_call_value(vm, acc->set, receiver, argv1, 1);
                        return;
                    }
                    m_throw_named(vm, "TypeError",
                                  "Cannot set property %s of '#<Object>' "
                                  "which has only a getter",
                                  symbol_render(key));
                }
            }
            /* an inherited accessor fires, or blocks the shadow when
             * non-writable (spec OrdinarySet; the string arm walks the
             * same law) */
            {
                int pd = 0;
                for (MValue pcur = m_next_proto_value(vm, obj);
                     pcur != M_NULL && pcur != M_UNDEFINED && pd < 64;
                     pd++, pcur = m_next_proto_value(vm, pcur)) {
                    MObject* p;
                    if (m_is_fn(pcur)) {
                        FnProp* q = fnprops_find(m_as_fn(pcur));
                        if (!q || !q->props) continue;
                        p = q->props;
                    } else if (m_is_arr(pcur)) {
                        int h = proto_hop_arr_set(vm, receiver, m_as_arr(pcur),
                                                  key, val);
                        if (h == 1) return;
                        if (h == 2) break;
                        continue;
                    } else {
                        if (!chain_hop_records(pcur, &p)) continue;
                    }
                    MAccessor* inh = m_object_find_accessor(p, key);
                    if (inh) {
                        if (inh->set != M_UNDEFINED) {
                            MValue argv1[1] = {val};
                            m_call_value(vm, inh->set, receiver, argv1, 1);
                            return;
                        }
                        m_throw_named(vm, "TypeError",
                                      "Cannot set property %s of '#<Object>' "
                                      "which has only a getter",
                                      symbol_render(key));
                    }
                    MValue* slot = m_object_find(p, key);
                    if (slot) {
                        int ia;
                        uint8_t at = m_object_own_attrs(p, key, &ia);
                        if (!ia && !(at & MP_WRITABLE))
                            m_throw_named(vm, "TypeError",
                                          "Cannot assign to read only "
                                          "property %s of object "
                                          "'#<Object>'",
                                          symbol_render(key));
                        break; /* inherited writable data: shadow wins */
                    }
                }
            }
            /* own data and own accessor are both handled above — this
             * point means no own record exists */
            if (!o->extensible)
                m_throw_named(vm, "TypeError",
                              "Cannot add property %s, object is not extensible",
                              symbol_render(key));
            m_object_set(o, key, val); /* length-eq fast paths never apply */
            if (forceAttrs) m_object_set_attrs(o, key, forceAttrs);
            return;
        }
        if (obj == M_UNDEFINED)
            m_throw_named(vm, "TypeError",
                          "Cannot set properties of undefined (setting '%s')",
                          symbol_render(key));
        if (obj == M_NULL)
            m_throw_named(vm, "TypeError",
                          "Cannot set properties of null (setting '%s')",
                          symbol_render(key));
        if (m_is_fn(obj)) {
            /* symbol statics on functions ride the fnprops side-object —
             * the mirror of the string statics' write arm, integrity level
             * and accessor interception included */
            FnProp* p = m_fnprops_attach(vm, m_as_fn(obj));
            if (!p->props) p->props = m_object_new();
            MAccessor* sacc = m_object_find_accessor(p->props, key);
            if (sacc) {
                if (sacc->set != M_UNDEFINED) {
                    MValue argv1[1] = {val};
                    m_call_value(vm, sacc->set, obj, argv1, 1);
                }
                return;
            }
            int isAccSym = 0;
            uint8_t at2 = m_object_own_attrs(p->props, key, &isAccSym);
            int hasOwn = m_object_find(p->props, key) != NULL || isAccSym;
            if (!hasOwn && m_fn_integrity(m_as_fn(obj)))
                m_throw_named(vm, "TypeError",
                              "Cannot add property %s, object is not extensible",
                              symbol_render(key));
            if (hasOwn && !isAccSym && !(at2 & MP_WRITABLE))
                m_throw_named(vm, "TypeError",
                              "Cannot assign to read only property %s "
                              "of function '%s'", symbol_render(key),
                              m_str_utf8dup(m_value_string(obj)));
            m_object_set(p->props, key, val);
            if (forceAttrs) m_object_set_attrs(p->props, key, forceAttrs);
            return;
        }
        if (m_is_arr(obj)) {
            array_named_set(vm, m_as_arr(obj), key, obj, val, forceAttrs);
            return;
        }
        if (m_is_promise(obj)) {
            /* the carrier named layer */
            carrier_named_set(vm, obj, key, obj, val, forceAttrs);
            return;
        }
        if (m_is_typedarray(obj)) {
            /* the named store — symbol props ride
             * the same law as named string props on views */
            carrier_named_set(vm, obj, key, obj, val, forceAttrs);
            return;
        }
        if (m_is_arraybuffer(obj)) {
            carrier_named_set(vm, obj, key, obj, val, forceAttrs);
            return;
        }
        if (m_is_dataview(obj)) {
            carrier_named_set(vm, obj, key, obj, val, forceAttrs);
            return;
        }
        if (m_is_set(obj))
            m_throw_named(vm, "TypeError",
                          "Cannot create properties on a Set (Mikro profile)");
        if (m_is_map(obj))
            m_throw_named(vm, "TypeError",
                          "Cannot create properties on a Map (Mikro profile)");
        m_throw_named(vm, "TypeError",
                      "Cannot create property on primitive (strict mode)");
    }
    /* the super-reference set (spec OrdinarySet with a distinct
     * receiver): the base chain's own descriptors govern — an accessor
     * pair fires with the receiver, a non-writable data descriptor
     * fails (strict universe) — and absent on the chain, the define
     * targets the receiver */
    if (obj == M_NULL || obj == M_UNDEFINED)
        m_throw_named(vm, "TypeError",
                      obj == M_NULL
                          ? "Cannot set properties of null (setting '%s')"
                          : "Cannot set properties of undefined (setting '%s')",
                      symbol_render(key));
    for (MValue cur = obj;;) {
        if (m_is_obj(cur)) {
            MObject* o = m_as_obj(cur);
            MAccessor* acc = m_object_find_accessor(o, key);
            if (acc) {
                if (acc->set != M_UNDEFINED) {
                    MValue argv1[1] = {val};
                    m_call_value(vm, acc->set, receiver, argv1, 1);
                    return;
                }
                m_throw_named(vm, "TypeError",
                              "Cannot set property %s of #<Object> which "
                              "has only a getter", symbol_render(key));
            }
            if (m_object_find(o, key)) {
                int ia;
                uint8_t at = m_object_own_attrs(o, key, &ia);
                if (!ia && !(at & MP_WRITABLE))
                    m_throw_named(vm, "TypeError",
                                  "Cannot assign to read only property %s of "
                                  "object '#<Object>'", symbol_render(key));
                break; /* writable data on the chain: the receiver governs */
            }
            cur = o->proto ? m_obj_value(o->proto) : M_NULL;
            if (cur == M_NULL) break;
            continue;
        }
        if (m_is_fn(cur)) {
            FnProp* p = fnprops_find(m_as_fn(cur));
            if (p && p->props) {
                MAccessor* acc = m_object_find_accessor(p->props, key);
                if (acc) {
                    if (acc->set != M_UNDEFINED) {
                        MValue argv1[1] = {val};
                        m_call_value(vm, acc->set, receiver, argv1, 1);
                        return;
                    }
                    m_throw_named(vm, "TypeError",
                                  "Cannot set property %s of function "
                                  "'#<Object>' which has only a getter",
                                  symbol_render(key));
                }
                if (m_object_find(p->props, key)) {
                    int ia;
                    uint8_t at = m_object_own_attrs(p->props, key, &ia);
                    if (!ia && !(at & MP_WRITABLE))
                        m_throw_named(vm, "TypeError",
                                      "Cannot assign to read only property %s "
                                      "of function '#<Object>'",
                                      symbol_render(key));
                    break; /* writable own static: the receiver governs */
                }
            }
            MValue fp = p ? p->dynParent : M_UNDEFINED;
            if (fp == M_UNDEFINED) fp = p ? p->fnProto : M_UNDEFINED;
            if (fp == M_NULL) break;
            if (fp == M_UNDEFINED && vm->fnStratumFP)
                fp = m_fn_value(vm->fnStratumFP);
            if (!m_is_fn(fp) && !m_is_obj(fp)) break; /* chain end: the receiver governs */
            cur = fp;
            continue;
        }
        /* a non-object chain link (a prototype-swapped literal home can
         * land on any family): nothing there governs, the receiver does */
        break;
    }
    if (m_is_fn(receiver)) {
        FnProp* p = m_fnprops_attach(vm, m_as_fn(receiver));
        if (!p->props) p->props = m_object_new();
        if (m_object_find_accessor(p->props, key))
            /* spec 2d-1: the receiver's accessor ends it (false) */
            m_throw_named(vm, "TypeError",
                          "Cannot redefine property %s (Mikro profile)",
                          symbol_render(key));
        MValue* rSlot = m_object_find(p->props, key);
        if (rSlot) {
            int ia;
            uint8_t at = m_object_own_attrs(p->props, key, &ia);
            if (!(at & MP_WRITABLE))
                m_throw_named(vm, "TypeError",
                              "Cannot assign to read only property %s "
                              "of function '%s'", symbol_render(key),
                              m_str_utf8dup(m_value_string(receiver)));
            *rSlot = val;
            return;
        }
        if (m_fn_integrity(m_as_fn(receiver)))
            m_throw_named(vm, "TypeError",
                          "Cannot add property %s, object is not extensible",
                          symbol_render(key));
        m_object_set(p->props, key, val);
        if (forceAttrs) m_object_set_attrs(p->props, key, forceAttrs);
        return;
    }
    if (!m_is_obj(receiver))
        m_throw_named(vm, "TypeError",
                      "Cannot assign to read only property %s (Mikro profile)",
                      symbol_render(key));
    MObject* r = m_as_obj(receiver);
    if (m_object_find_accessor(r, key))
        /* spec 2d-1: the receiver's accessor ends it (false) */
        m_throw_named(vm, "TypeError",
                      "Cannot redefine property %s (Mikro profile)",
                      symbol_render(key));
    MValue* rSlot = m_object_find(r, key);
    if (rSlot) {
        int ia;
        uint8_t at = m_object_own_attrs(r, key, &ia);
        if (!(at & MP_WRITABLE))
            m_throw_named(vm, "TypeError",
                          "Cannot assign to read only property %s of "
                          "object '#<Object>'", symbol_render(key));
        *rSlot = val; /* OrdinarySet: value only, attributes unchanged */
        return;
    }
    if (!r->extensible)
        m_throw_named(vm, "TypeError",
                      "Cannot add property %s, object is not extensible",
                      symbol_render(key));
    m_object_set(r, key, val); /* a fresh W|E|C slot (spec CreateDataProperty) */
    if (forceAttrs) m_object_set_attrs(r, key, forceAttrs);
}
