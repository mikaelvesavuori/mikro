/* obj-array.c — the array tier (the array-like layer, array natives,
 * the ES2023 copy-method family, the species helpers, the Array
 * registries and their accessors), split from object.c
 * (the strata table); the corpus byte-diff pins behavior.
 * Shared cross-stratum helpers live in object-internal.h. */
#include "object.h"
#include "object-internal.h"
#include "gc.h"
#include "codec.h"
#include "vm.h"
#include "host.h"
#include <math.h>
#include <strings.h>

/* — the array-like layer: spec-generic receivers for the family that
 * library code actually calls on non-arrays (arguments objects, plain
 * objects with a length). Real arrays take the fast path; strings are
 * index-readable; plain objects read through their own+chain props with
 * accessor support (getter lengths). The mutating family (sort/splice/
 * reverse/fill/copyWithin/flat/push/pop/...) stays array-only — loud,
 * documented. — */

/* shared ToLength clamp for the object-length read (spec: NaN/<=0 -> 0,
 * ToLength's 2^53-1 ceiling) */
uint64_t arrlike_clamp_len(double d) {
    if (isnan(d) || d <= 0) return 0;
    if (d >= 9007199254740991.0) return 9007199254740991ull;
    return (uint64_t)trunc(d);
}

void arrlike_init(VM* vm, MValue thisv, const char* who, ArrLike* a) {
    a->arr = NULL; a->obj = NULL; a->str = NULL; a->self = thisv; a->len = 0;
    if (thisv == M_NULL || thisv == M_UNDEFINED)
        m_throw_named(vm, "TypeError",
                      "Array.prototype.%s called on null or undefined", who);
    if (m_is_arr(thisv)) {
        a->arr = m_as_arr(thisv);
        a->len = a->arr->len;
        return;
    }
    {
        MString* sw = string_wrapper_str(thisv);
        if (sw) {
            a->str = sw;
            a->len = sw->len;
            return;
        }
    }
    if (m_is_string(thisv)) {
        /* spec O = ToObject(this value) — the wrapper is the third
         * callback argument (o instanceof String); keep the MString for
         * the element fast path */
        a->str = m_as_string(thisv);
        a->self = m_box_primitive(vm, thisv);
        a->len = a->str->len;
        return;
    }
    if (m_is_number(thisv) || m_is_bool(thisv) || m_is_sym(thisv)) {
        /* spec ToObject(this value) — the wrapper is the receiver */
        MValue boxed = m_box_primitive(vm, thisv);
        a->obj = m_as_obj(boxed);
        a->self = boxed;
        /* full Get on the box (walks kind-proto; absence -> undefined) */
        MValue lv = get_prop_key(vm, boxed,
                                  m_ptr_value(m_string_ascii("length")));
        a->len = arrlike_clamp_len(m_to_number_value(vm, lv));
        return;
    }
    if (m_is_fn(thisv)) {
        /* array-like functions (fun[0]=…, fun[1]=… — the own-prop rows):
         * own index slots live on the FnProp side-object; length rides
         * the arity law */
        FnProp* p = fnprops_find(m_as_fn(thisv));
        a->self = thisv;
        if (p && p->props) a->obj = p->props;
        MValue lv = get_prop_key(vm, thisv,
                                  m_ptr_value(m_string_ascii("length")));
        a->len = arrlike_clamp_len(m_to_number_value(vm, lv));
        return;
    }
    if (m_is_typedarray(thisv)) {
        /* LengthOfArrayLike = ToLength(ToNumber(Get(length))) — the
         * full Get law: an own "length" (defineProperty'd on the buffer)
         * shadows the brand (the typed-array concat rows pin it) */
        MValue lv = get_prop_key(vm, thisv,
                                  m_ptr_value(m_string_ascii("length")));
        a->self = thisv;
        a->len = arrlike_clamp_len(m_to_number_value(vm, lv));
        return;
    }
    if (m_is_obj(thisv)) {
        a->obj = m_as_obj(thisv);
        /* LengthOfArrayLike = ToLength(ToNumber(Get(length))) — the
         * full Get law: own accessor fires, own data slot, else the
         * inherited length through the prototype chain (the inherited
         * rows demand it); ToNumber walks the protocol; abrupts
         * propagate raw through the unwind */
        MValue lv = get_prop_key(vm, thisv,
                                  m_ptr_value(m_string_ascii("length")));
        a->len = arrlike_clamp_len(m_to_number_value(vm, lv));
        return;
    }
    /* primitives (number/boolean/symbol): ToObject yields a wrapper
     * with no length: empty (spec) */
}

/* 1 when the element is present; *out always readable (undefined when
 * absent) — holes and missing own keys are both absent, per spec */
int arrlike_get(VM* vm, ArrLike* a, uint64_t i, MValue* out) {
    if (a->arr) {
        /* spec Get(O, ToString(i)): an own index accessor intercepts —
         * mikro's arrays carry index descriptors on the idxAttrs tier
         * (frozen/sealed/defineProperty'd index rows) */
        MArray* ar = a->arr;
        if (ar->idxAttrs) {
            char ib[16];
            arr_index_count(ib, sizeof ib, (uint32_t)i); /* arrlike caps are 2^32-wide */
            MAccessor* acc = m_object_find_accessor(ar->idxAttrs,
                                                    m_ptr_value(m_string_ascii(ib)));
            if (acc) {
                *out = acc->get != M_UNDEFINED
                    ? m_call_value(vm, acc->get, m_arr_value(ar), NULL, 0)
                    : M_UNDEFINED;
                return 1;
            }
        }
        int p = m_array_has(ar, (uint32_t)i);
        if (p) { *out = m_array_get(ar, (uint32_t)i); return 1; }
        /* spec OrdinaryGet: an absent own index walks the prototype
         * chain — the per-instance override first (setPrototypeOf on
         * the receiver), then Array.prototype; inherited accessors
         * fire with the original receiver */
        if (m_proto_chain_index_get(vm, a->self, (uint32_t)i, out))
            return 1;
        *out = M_UNDEFINED;
        return 0;
    }
    if (a->str) {
        if (i >= a->len) { *out = M_UNDEFINED; return 0; }
        *out = m_ptr_value(m_string_units(a->str->units + (size_t)i, 1));
        return 1;
    }
    if (m_is_typedarray(a->self)) {
        /* decode through the full Get law (brand + canonical index) */
        MValue ik = m_ptr_value(m_number_string((double)i));
        *out = get_prop_key(vm, a->self, ik);
        return 1;
    }
    if (a->obj || m_is_fn(a->self)) {
        MValue ik = m_ptr_value(
            m_number_string((double)i)); /* canonical "0" "1" … */
        if (a->obj) {
            MAccessor* acc = m_object_find_accessor(a->obj, ik);
            if (acc) {
                *out = acc->get != M_UNDEFINED
                    ? m_call_value(vm, acc->get, a->self, NULL, 0) : M_UNDEFINED;
                return 1;
            }
            MValue* slot = m_object_find(a->obj, ik);
            if (slot) { *out = *slot; return 1; }
        }
        /* missing own ko: the prototype chain (HasProperty, per spec) —
         * walked via m_next_proto_value so every hop kind is crossed:
         * plain MObjects (their own accessors/slots fire with the
         * receiver, `a->self`), the array-typed proto hops
         * (mint_proto_link: the hop's idxAttrs accessors fire and its
         * live elements are read), and fn-typed side-objects */
        {
            int pd = 0;
            MAccessor* acc;
            for (MValue cur = m_next_proto_value(vm, a->self);
                 cur != M_NULL && cur != M_UNDEFINED && pd < 64;
                 pd++, cur = m_next_proto_value(vm, cur)) {
                if (m_is_arr(cur)) {
                    MArray* an = m_as_arr(cur);
                    char ib2[16];
                    snprintf(ib2, sizeof ib2, "%u", (uint32_t)i);
                    MValue kv = m_ptr_value(m_string_new(ib2,
                                          (uint32_t)strlen(ib2)));
                    MAccessor* hia = an->idxAttrs
                        ? m_object_find_accessor(an->idxAttrs, kv) : NULL;
                    if (hia) {
                        *out = hia->get != M_UNDEFINED
                                   ? m_call_value(vm, hia->get, a->self,
                                                  NULL, 0)
                                   : M_UNDEFINED;
                        return 1;
                    }
                    if (m_array_has(an, (uint32_t)i)) {
                        *out = m_array_get(an, (uint32_t)i);
                        return 1;
                    }
                    continue;
                }
                if (m_is_fn(cur)) {
                    FnProp* q = fnprops_find(m_as_fn(cur));
                    if (q && q->props) {
                        acc = m_object_find_accessor(q->props, ik);
                        if (acc) {
                            *out = acc->get != M_UNDEFINED
                                       ? m_call_value(vm, acc->get, a->self,
                                                      NULL, 0)
                                       : M_UNDEFINED;
                            return 1;
                        }
                        MValue* fs = m_object_find(q->props, ik);
                        if (fs) { *out = *fs; return 1; }
                    }
                    continue;
                }
                if (m_is_obj(cur)) {
                    MObject* p = m_as_obj(cur);
                    acc = m_object_find_accessor(p, ik);
                    if (acc) {
                        *out = acc->get != M_UNDEFINED
                                   ? m_call_value(vm, acc->get, a->self,
                                                  NULL, 0)
                                   : M_UNDEFINED;
                        return 1;
                    }
                    MValue* ps = m_object_find(p, ik);
                    if (ps) { *out = *ps; return 1; }
                    continue;
                }
                break; /* a family link: out of the profile */
            }
        }
        *out = M_UNDEFINED;
        return 0;
    }
    *out = M_UNDEFINED;
    return 0;
}

/* spec CreateListFromArrayLike(items) — the argument list
 * Function.prototype.apply builds out of an array-like receiver.
 * items is guaranteed an Object (the caller gates primitives). Every
 * index read rides the same arrlike machinery the array methods ride —
 * the Get law (poisoned length/index accessors, holes, the shared
 * prototype walk) holds here too. A receiver longer than the slice
 * ceiling refuses loudly (the ceiling family). */
MArray* m_create_list_from_array_like(struct VM* vm, MValue items) {
    ArrLike a;
    arrlike_init(vm, items, "apply", &a);
    if (a.len > ARRAY_MAX_LEN)
        m_throw_named(vm, "RangeError",
                      "CreateListFromArrayLike exceeds the slice ceiling");
    MArray* out = m_array_new();
    for (uint64_t i = 0; i < a.len; i++) {
        MValue item = M_UNDEFINED;
        (void)arrlike_get(vm, &a, i, &item);
        m_array_set(out, (uint32_t)i, item);
    }
    return out;
}


/* spec Set(O, ToString(k), v, true) for the generic receiver path:
 * arrays round-trip slots, strings always fail (TypeError in the strict
 * universe), objects/fns ride the ordinary-Set law (accessors fire,
 * unwritable/absent-setter strict-throws) */
static void arrlike_set_idx(VM* vm, ArrLike* a, uint64_t i, MValue v) {
    if (a->arr) {
        /* spec Set(O, ToString(i)) on an array: the own accessor tier
         * fires (a setter-less pair throws in the strict universe),
         * else the ordinary-index write guard (non-writable/sealed) */
        MArray* ar = a->arr;
        char ib[24];
        snprintf(ib, sizeof ib, "%llu", (unsigned long long)i);
        MValue ikv = m_ptr_value(m_string_new(ib, (uint32_t)strlen(ib)));
        MAccessor* acc = ar->idxAttrs ? m_object_find_accessor(
            ar->idxAttrs, ikv) : NULL;
        if (acc) {
            if (acc->set == M_UNDEFINED)
                m_throw_named(vm, "TypeError",
                              "Cannot set property %s of [object Array] "
                              "which has only a getter", ib);
            MValue argv[1] = {v};
            m_call_value(vm, acc->set, a->self, argv, 1);
            return;
        }
        set_index(vm, a->self, ikv, v);
        return;
    }
    if (a->str)
        m_throw_named(vm, "TypeError",
                      "Cannot create property '%u' on a string", i);
    MValue ik = m_ptr_value(m_number_string((double)i));
    set_index(vm, a->obj ? m_obj_value(a->obj) : a->self, ik, v);
}

/* spec HasProperty(O, ToString(i)) — a live presence query:
 * own idxAttrs accessor or present item or the kind-proto hop */
static int arrlike_has(VM* vm, ArrLike* a, uint64_t i, int* present) {
    char ib[24];
    snprintf(ib, sizeof ib, "%llu", (unsigned long long)i);
    MValue ikv = m_ptr_value(m_string_new(ib, (uint32_t)strlen(ib)));
    if (a->arr) {
        MArray* ar = a->arr;
        if (ar->idxAttrs) {
            MAccessor* acc = m_object_find_accessor(ar->idxAttrs, ikv);
            if (acc) { *present = 1; return 1; }
        }
        if (i <= 4294967295ull && m_array_has(ar, (uint32_t)i)) {
            *present = 1; return 1;
        }
        for (MObject* proto = m_vm_kind_proto(vm, "Array");
             proto; proto = proto->proto) {
            if (m_object_find_accessor(proto, ikv) ||
                m_object_find(proto, ikv)) { *present = 1; return 1; }
        }
        *present = 0; return 1;
    }
    MValue v;
    int p = arrlike_get(vm, a, i, &v); /* string/obj/fn receivers reuse it */
    *present = !!p; return p;
}

/* spec ArrayCreate(count): count > 2^32 - 1 throws a RangeError *before*
 * any allocation — the near-limit rows demand the throw; a truncated
 * 32 gb attempt segfaulted the engine (the map/slice crash rows) */
static void arrlike_result_resize(VM* vm, MArray* r, uint64_t len) {
    if (len > 4294967295ull)
        m_throw_named(vm, "RangeError", "Invalid array length");
    m_array_resize(r, (uint32_t)len);
}

/* spec Delete(O, ToString(k)) — copyWithin's "source absent" arm.
 * Arrays round-trip M_HOLE at the call site (an absent slot is the
 * hole), strings fail, plain objects lose the own slot. Spec is
 * DeletePropertyOrThrow here: a non-configurable own slot throws the
 * delete-abrupt TypeError (row return-abrupt-from-delete-target) */
static void arrlike_delete_idx(VM* vm, ArrLike* a, uint64_t i) {
    (void)vm;
    MValue ik = m_ptr_value(m_number_string((double)i));
    if (a->arr) {
        /* spec DeletePropertyOrThrow on an own accessor/descriptor
         * record: non-configurable refuses (node's message), else the
         * record goes and the slot becomes a real hole */
        MArray* ar = a->arr;
        if (ar->idxAttrs) {
            char ib[24];
            snprintf(ib, sizeof ib, "%llu", (unsigned long long)i);
            MValue ikv = m_ptr_value(m_string_new(ib, (uint32_t)strlen(ib)));
            int isAcc;
            uint8_t at = m_object_own_attrs(ar->idxAttrs, ikv, &isAcc);
            if ((m_object_find(ar->idxAttrs, ikv) || isAcc) &&
                !(at & MP_CONFIGURABLE))
                m_throw_named(vm, "TypeError",
                              "Cannot delete property '%s' of "
                              "[object Array]", ib);
            m_object_delete(ar->idxAttrs, ikv);
        }
        /* spec DeletePropertyOrThrow on an absent index creates nothing —
         * m_array_set grows the array for i >= len, which would resurrect
         * the deleted tail as holes and re-grow length */
        if (i <= 4294967295ull && i < ar->len)
            ar->items[(uint32_t)i] = M_HOLE;
        return;
    }
    if (a->str) return;
    if (a->obj) {
        if (m_object_find(a->obj, ik) || m_object_find_accessor(a->obj, ik)) {
            int isAcc;
            uint8_t at = m_object_own_attrs(a->obj, ik, &isAcc);
            if (!(at & MP_CONFIGURABLE))
                m_throw_named(vm, "TypeError",
                              "Cannot delete property '%llu' of #<Object>",
                              (unsigned long long)i);
        }
        m_object_delete(a->obj, ik);
    }
}

/* — array natives (receiver: MArray) — */

static MValue native_push(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_arr(thisv)) {
        /* the generic arm (spec IsArrayLike): the near-integer-limit-
         * set-failure row — Set on the non-writable index throws */
        ArrLike A; arrlike_init(vm, thisv, "push", &A);
        double lenD = (double)A.len;
        if (lenD + (double)argc > 9007199254740991.0)
            m_throw_named(vm, "TypeError",
                          "Cannot add property, exceeding the maximum "
                          "safe integer");
        double k = lenD;
        for (uint32_t i = 0; i < argc; i++) {
            arrlike_set_idx(vm, &A, (uint64_t)(lenD + i), args[i]);
            k = lenD + i + 1;
        }
        /* Set(O, "length", k, Throw) */
        set_index(vm, A.obj ? m_obj_value(A.obj) : A.self,
                  m_ptr_value(m_string_ascii("length")),
                  m_number_value(k));
        return m_number_value(k);
    }
    /* spec: every element write is a full OrdinarySet — own idxAttrs
     * accessors/descriptors fire, the Array.prototype[I] accessors
     * fire against the receiver (the set-length rows pin both), the
     * write guard throws on frozen/sealed growth; no pre-gate here —
     * the element Set must run first (a prototype accessor may freeze
     * the array mid-loop) and only the Set("length") step after it
     * throws on the frozen length */
    ArrLike A; arrlike_init(vm, thisv, "push", &A);
    for (uint32_t i = 0; i < argc; i++) {
        arrlike_set_idx(vm, &A, A.len, args[i]);
        A.len++;
    }
    /* spec: Set(O, "length", 𝔽(len), true) runs even with zero items —
     * a non-writable length throws even for the same value (node-true
     * on frozen arrays and defineProperty-frozen length) */
    set_index(vm, thisv, m_ptr_value(m_string_ascii("length")),
              m_number_value((double)A.len));
    return m_number_value((double)A.len);
}

static MValue native_pop(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_arr(thisv)) m_throw_named(vm, "TypeError", " Array.prototype.pop on non-array");
    MArray* a = m_as_arr(thisv);
    MValue lenKey = m_ptr_value(m_string_ascii("length"));
    if (a->len == 0) {
        /* spec: Set(O, "length", 0, true) — the frozen-length write
         * throws even on empty arrays */
        set_index(vm, thisv, lenKey, m_number_value(0));
        return M_UNDEFINED;
    }
    ArrLike A; arrlike_init(vm, thisv, "pop", &A);
    uint64_t idx = A.len - 1;
    /* spec: Get(O, ToString(idx)) — own/proto accessors fire; a getter
     * may freeze the array mid-flight (the set-length rows) */
    MValue v;
    if (!arrlike_get(vm, &A, idx, &v)) v = M_UNDEFINED;
    /* spec: DeletePropertyOrThrow(O, idx) — presence-based */
    arrlike_delete_idx(vm, &A, idx);
    /* spec: Set(O, "length", idx, true) — the VM's shrink law (lenRO
     * throws, index records deleted) runs the whole step */
    set_index(vm, thisv, lenKey, m_number_value((double)idx));
    return v;
}

static MValue native_shift(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_arr(thisv)) m_throw_named(vm, "TypeError", " Array.prototype.shift on non-array");
    MArray* a = m_as_arr(thisv);
    MValue lenKey = m_ptr_value(m_string_ascii("length"));
    if (a->len == 0) {
        /* spec: Set(O, "length", 0, true) — the frozen-length write
         * throws even on empty arrays */
        set_index(vm, thisv, lenKey, m_number_value(0));
        return M_UNDEFINED;
    }
    ArrLike A; arrlike_init(vm, thisv, "shift", &A);
    uint64_t len = A.len;
    /* spec: first = Get(O, "0") — own/proto accessors fire */
    MValue v;
    if (!arrlike_get(vm, &A, 0, &v)) v = M_UNDEFINED;
    /* spec: k = 1 .. len-1 — move present elements left, deleting the
     * emptied rightmost slot (holes delete too) */
    for (uint64_t k = 1; k < len; k++) {
        int present = 0;
        arrlike_has(vm, &A, k, &present);
        if (present) {
            MValue ev;
            arrlike_get(vm, &A, k, &ev);
            arrlike_set_idx(vm, &A, k - 1, ev);
        } else {
            arrlike_delete_idx(vm, &A, k - 1);
        }
    }
    /* spec: DeletePropertyOrThrow(O, ToString(len-1)) */
    arrlike_delete_idx(vm, &A, len - 1);
    /* spec: Set(O, "length", len-1, true) */
    set_index(vm, thisv, lenKey, m_number_value((double)len - 1));
    return v;
}

static MValue native_unshift(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_arr(thisv)) {
        /* the generic arm (spec IsArrayLike): walk from the top —
         * the length-near-integer-limit row's getter throws StopUnshift */
        ArrLike A; arrlike_init(vm, thisv, "unshift", &A);
        double lenD = (double)A.len;
        if (lenD + (double)argc > 9007199254740991.0)
            m_throw_named(vm, "TypeError",
                          "Cannot add property, exceeding the maximum "
                          "safe integer");
        if (argc > 0) { /* node's zero-argument shortcut: no identity walk */
        double k = lenD + (double)argc - 1;
        for (; k >= (double)argc; k--) {
            uint64_t from = (uint64_t)(k - (double)argc);
            int present = 0;
            arrlike_has(vm, &A, from, &present);
            if (present) {
                MValue v;
                arrlike_get(vm, &A, from, &v);
                arrlike_set_idx(vm, &A, (uint64_t)k, v);
            } else {
                arrlike_delete_idx(vm, &A, (uint64_t)k);
            }
        }
        for (uint32_t j = 0; j < argc; j++)
            arrlike_set_idx(vm, &A, (uint64_t)j, args[j]);
        }
        set_index(vm, A.obj ? m_obj_value(A.obj) : A.self,
                  m_ptr_value(m_string_ascii("length")),
                  m_number_value(lenD + (double)argc));
        return m_number_value(lenD + (double)argc);
    }
    /* the same OrdinarySet law as push: every element write rides the
     * full walk (own idxAttrs accessors, Array.prototype[I] accessors
     * against the receiver, the write guard on growth) */
    ArrLike A; arrlike_init(vm, thisv, "unshift", &A);
    uint64_t old = A.len;
    if (argc > 0) {
        /* shift right through the full OrdinarySet (accessors fire,
         * holes delete-then-recreate) */
        for (uint64_t k = old + (uint64_t)argc; k-- > (uint64_t)argc;) {
            uint64_t from = k - (uint64_t)argc;
            int present = 0;
            arrlike_has(vm, &A, from, &present);
            if (present) {
                MValue v;
                arrlike_get(vm, &A, from, &v);
                arrlike_set_idx(vm, &A, k, v);
            } else {
                arrlike_delete_idx(vm, &A, k);
            }
        }
        for (uint32_t j = 0; j < argc; j++)
            arrlike_set_idx(vm, &A, (uint64_t)j, args[j]);
    }
    /* spec: Set(O, "length", 𝔽(len + argc), true) runs even with zero
     * items — a non-writable length throws even for the same value */
    set_index(vm, thisv, m_ptr_value(m_string_ascii("length")),
              m_number_value((double)old + (double)argc));
    return m_number_value((double)old + (double)argc);
}

static MValue native_indexOf(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    ArrLike A; arrlike_init(vm, thisv, "indexOf", &A);
    if (A.len == 0) return m_number_value(-1.0); /* len check first — the fromIndex coercion must not evaluate (spec) */
    MValue needle = argc > 0 ? args[0] : M_UNDEFINED;
    double d = argc > 1 ? m_to_number_value(vm, args[1]) : 0;
    d = trunc(isnan(d) ? 0 : d);
    if (d < 0) d += (double)A.len; /* spec: negative wraps; below 0 -> 0 */
    uint64_t k = d < 0 ? 0 : (d >= (double)A.len ? A.len : (uint64_t)trunc(d));
    for (uint64_t i = k; i < A.len; i++) {
        MValue v;
        if (!arrlike_get(vm, &A, i, &v)) continue; /* absent is skipped */
        if (m_strict_eq(v, needle)) return m_number_value((double)i);
    }
    return m_number_value(-1.0);
}

static MValue native_lastIndexOf(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    ArrLike A; arrlike_init(vm, thisv, "lastIndexOf", &A);
    if (A.len == 0) return m_number_value(-1.0); /* len check first (spec) */
    MValue needle = argc > 0 ? args[0] : M_UNDEFINED;
    int64_t k = (int64_t)A.len - 1;
    if (argc > 1) {
        double d = m_to_number_value(vm, args[1]);
        d = trunc(isnan(d) ? 0 : d);
        /* the clamps run in double space: (int64_t) of ±Infinity (or
         * any |d| > 2^63) is undefined in C and folds INT64_MIN on
         * x86-64, which walked the loop bound through it instead of
         * pinning the spec's fromIndex ceiling */
        if (d < 0) {
            d += (double)A.len;
            if (d < 0) return m_number_value(-1.0); /* nothing to search */
            k = d < (double)(int64_t)A.len - 1 ? (int64_t)d
                                               : (int64_t)A.len - 1;
        } else {
            k = d > (double)(int64_t)A.len - 1 ? (int64_t)A.len - 1
                                               : (int64_t)d;
        }
    }
    for (int64_t i = k; i >= 0; i--) {
        MValue v;
        if (!arrlike_get(vm, &A, (uint64_t)i, &v)) continue;
        if (m_strict_eq(v, needle)) return m_number_value((double)i);
    }
    return m_number_value(-1.0);
}

static MValue native_includes(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    ArrLike A; arrlike_init(vm, thisv, "includes", &A);
    /* spec: len 0 → false before ToInteger(fromIndex) (the fromIndex
     * valueOf must not fire — the length-zero rows pin it) */
    if (A.len == 0) return M_FALSE;
    MValue needle = argc > 0 ? args[0] : M_UNDEFINED;
    double d = argc > 1 ? m_to_number_value(vm, args[1]) : 0;
    d = trunc(isnan(d) ? 0 : d);
    if (d < 0) {
        d += (double)A.len;
        if (d < 0) d = 0; /* includes wraps to the start, unlike indexOf */
    }
    uint64_t k = d >= (double)A.len ? A.len : (uint64_t)trunc(d);
    for (uint64_t i = k; i < A.len; i++) {
        MValue v;
        if (!arrlike_get(vm, &A, i, &v))
            v = M_UNDEFINED; /* includes reads holes as undefined (ES2016:
                the no-HasProperty search — unlike indexOf) */
        if (m_is_number(v) && m_is_number(needle)) {
            double x = m_as_double(v), y = m_as_double(needle);
            if (x == y || (isnan(x) && isnan(y))) return M_TRUE; /* svz */
            continue;
        }
        if (m_strict_eq(v, needle)) return M_TRUE;
    }
    return M_FALSE;
}

static MValue native_join(VM* vm, MValue thisv, MValue* args, uint32_t argc);
/* Array.prototype.toLocaleString : ToObject, LengthOfArrayLike,
 * comma join over each element's toLocaleString result — elements are
 * Invoked with no arguments (Intl-absent profile: the separator is ","),
 * nullish elements are skipped, Invoke's non-callable lookup is a
 * TypeError, ToString walks the protocol */
static MValue native_array_to_locale_string(VM* vm, MValue thisv,
                                           MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    ArrLike A; arrlike_init(vm, thisv, "toLocaleString", &A);
    MValue tlsKey = m_ptr_value(m_string_ascii("toLocaleString"));
    uint16_t* out = malloc(16 * sizeof(uint16_t));
    size_t cap = 16, n = 0;
    if (!out) m_fatal("out of memory");
    for (uint64_t i = 0; i < A.len; i++) {
        if (i > 0) { /* separator before every position past the first */
            if (n + 1 > cap) { cap *= 2; out = realloc(out, cap * sizeof(uint16_t)); if (!out) m_fatal("out of memory"); }
            out[n++] = ',';
        }
        MValue el;
        if (!arrlike_get(vm, &A, i, &el)) el = M_UNDEFINED; /* absent reads undefined */
        if (el == M_UNDEFINED || el == M_NULL) continue; /* skipped: empty field */
        MValue lookup = (!m_is_obj(el) && !m_is_fn(el) && !m_is_arr(el) && !m_is_string(el))
                            ? m_box_primitive(vm, el)
                            : el;
        MValue fn = get_prop_key(vm, lookup, tlsKey);
        if (!m_is_fn(fn))
            m_throw_named(vm, "TypeError",
                          "element %llu has a non-callable toLocaleString",
                          (unsigned long long)i);
        MValue res = m_call_value(vm, fn, el, NULL, 0);
        MString* r = m_as_string(m_vm_to_string(vm, res));
        if (n + r->len > cap) { cap = (n + r->len) * 2 + 16; out = realloc(out, cap * sizeof(uint16_t)); if (!out) m_fatal("out of memory"); }
        memcpy(out + n, r->units, (size_t)r->len * sizeof(uint16_t));
        n += r->len;
    }
    MString* res = m_string_units(out, (uint32_t)n);
    free(out);
    return m_ptr_value(res);
}

/* Array.prototype.toString (sec-array.prototype.tostring): array = ?
 * ToObject(this value); func = ? Get(array, "join"); a callable func is
 * called with array; otherwise the intrinsic %Object.prototype.toString%
 * — not %Array.prototype.join% (node-pinned:
 * `Array.prototype.toString.call(false) === "[object Boolean]"`) */
static MValue object_proto_to_string_intrinsic(VM* vm) {
    static MValue cached = M_UNDEFINED; /* / resolve once per boot */
    if (cached == M_UNDEFINED) {
        MObject* p = m_vm_kind_proto(vm, "Object");
        cached = p ? get_prop_key(vm, m_obj_value(p),
                                  m_ptr_value(m_string_ascii("toString")))
                   : M_UNDEFINED;
    }
    return cached;
}
static MValue native_array_to_string(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    if (thisv == M_UNDEFINED || thisv == M_NULL || thisv == M_HOLE)
        m_throw_named(vm, "TypeError", "Cannot convert undefined or null to object");
    MValue array = (m_is_string(thisv) || m_is_number(thisv) ||
                    m_is_bool(thisv) || m_is_sym(thisv))
        ? m_box_primitive(vm, thisv) : thisv;
    MValue func = get_prop_key(vm, array, m_ptr_value(m_string_ascii("join")));
    if (!m_is_fn(func)) func = object_proto_to_string_intrinsic(vm);
    return m_call_value(vm, func, array, NULL, 0);
}

/* String.prototype.toString: the identity face (node: "abc".toString()
 * is "abc"; the string arm also borrowed the flat until the rewrite) */
/* spec String.prototype.toString/valueOf (sec-string.prototype.tostring/
 * valueof): the receiver must be a String exotic — a primitive String
 * or a String wrapper; anything else throws TypeError (node's
 * exact texts). The rest of the String.prototype family coerces via
 * ToString (sec-string.prototype.* algorithms open with S = ?
 * ToString(this value)) */
MValue m_this_string_prim(VM* vm, MValue thisv, const char* who) {
    if (m_is_string(thisv)) return thisv;
    if (m_is_obj(thisv)) {
        MValue* s = m_object_find(m_as_obj(thisv),
                                  m_ptr_value(m_wrapper_prim_key()));
        if (s && m_is_string(*s)) return *s;
    }
    m_throw_named(vm, "TypeError",
                  "String.prototype.%s requires that 'this' be a String",
                  who);
}
/* spec String.prototype.valueOf — thisStringValue, the slot string */
MValue native_string_value_of(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    return m_this_string_prim(vm, thisv, "valueOf");
}

MValue native_string_to_locale_string(VM* vm, MValue thisv,
                                             MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    /* node's String face of toLocaleString = Invoke(this, "toString") —
     * the primitive receiver stays primitive (the getter rows) */
    (void)str_this(vm, thisv, "toLocaleString"); /* throws for foreign kinds — receiver kept as-is */
    MValue fn = get_prop_key(vm, thisv, m_ptr_value(m_string_ascii("toString")));
    if (!m_is_fn(fn))
        m_throw_named(vm, "TypeError",
                      "String.prototype.toLocaleString: toString is not a function");
    return m_call_value(vm, fn, thisv, NULL, 0);
}
MValue native_string_to_string(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    MString* s = m_as_string(m_this_string_prim(vm, thisv, "toString"));
    return m_ptr_value(m_string_units(s->units, s->len));
}

static MValue native_join(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    ArrLike A; arrlike_init(vm, thisv, "join", &A);
    MString* sep = argc > 0 && args[0] != M_UNDEFINED
                       ? m_as_string(m_vm_to_string(vm, args[0]))
                       : m_string_ascii(",");
    /* single pass: the spec evaluates ToString(element) once per
     * element and appends (a stateful toString must not fire twice) */
    size_t cap = 32, len = 0;
    uint16_t* buf = malloc(cap * sizeof(uint16_t));
    if (!buf) m_fatal("out of memory");
    for (uint64_t i = 0; i < A.len; i++) {
        if (i) {
            while (len + sep->len + 1 > cap) cap *= 2;
            buf = realloc(buf, cap * sizeof(uint16_t));
            if (!buf) m_fatal("out of memory");
            memcpy(buf + len, sep->units, (size_t)sep->len * sizeof(uint16_t));
            len += sep->len;
        }
        MValue v;
        (void)arrlike_get(vm, &A, i, &v); /* absent -> undefined -> empty */
        if (v == M_UNDEFINED || v == M_NULL || v == M_HOLE) continue;
        /* spec ToString for the element — the full protocol (user
         * toString/valueOf, @@toPrimitive; abrupts propagate) */
        MString* ev = m_as_string(m_vm_to_string(vm, v));
        while (len + ev->len + 1 > cap) cap *= 2;
        buf = realloc(buf, cap * sizeof(uint16_t));
        if (!buf) m_fatal("out of memory");
        memcpy(buf + len, ev->units, (size_t)ev->len * sizeof(uint16_t));
        len += ev->len;
    }
    MString* out = m_string_units(buf, (uint32_t)len);
    free(buf);
    return m_ptr_value(out);
}
/* fwd: the shared species helpers (defined with the species tier) */
static MValue array_species_create(VM* vm, MValue original, double length,
                                   int* threw, MValue* err);

static MValue native_slice(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    ArrLike A; arrlike_init(vm, thisv, "slice", &A);
    uint64_t from = 0, to = A.len;
    if (argc > 0) {
        double d = m_to_number_value(vm, args[0]);
        if (!isnan(d)) {
            if (d < 0) d += (double)A.len;
            /* the ceiling check runs in double space: gcc's x86-64
             * unsigned conversion of ±Infinity folds to 0 (the
             * cvttsd2si(Inf) + 2^63 sequence wraps back), so a cast
             * of +Infinity landed at "0", slicing from the head
             * instead of past the tail. The cast only sees values
             * already proven inside (0, len). */
            from = d <= 0 ? 0 : (d >= (double)A.len ? A.len : (uint64_t)trunc(d));
        }
    }
    if (argc > 1 && args[1] != M_UNDEFINED) {
        double d = m_to_number_value(vm, args[1]);
        if (isnan(d)) d = 0; /* NaN end: ToIntegerOrInfinity(NaN) = +0; undefined stays len */
        if (d < 0) d += (double)A.len;
        to = d <= 0 ? 0 : (d >= (double)A.len ? A.len : (uint64_t)trunc(d));
    }
    if (to < from) to = from;
    /* ArraySpeciesCreate(O, count) — the fake-Ctor rows mint the
     * species object; holes ride as absent props (spec) */
    MValue boxedSlice = A.self;
    int threw = 0;
    MValue err = M_UNDEFINED;
    MValue A2 = array_species_create(vm, boxedSlice,
                                     (double)(to - from), &threw, &err);
    if (threw) m_throw(vm, err);
    uint64_t k = 0;
    for (uint64_t i = from; i < to; i++, k++) {
        MValue v;
        if (!arrlike_get(vm, &A, i, &v))
            continue; /* HasProperty-gated: slice results keep holes */
        MValue defErr = M_UNDEFINED;
        if (!fa_define_index(vm, A2, (double)k, v, &defErr))
            m_throw(vm, defErr);
    }
    m_vm_set_prop(vm, A2, "length", m_number_value((double)(to - from)));
    return A2;
}

/* forward decls — the fromAsync tier's CreateDataPropertyOrThrow
 * (defined later with the fromAsync tier) — the concat/flat tiers use
 * the same define law */
/* carrier-store targets — arrays, promise faces, and the
 * views — carry a lazily-minted named side-store; an own __proto__
 * slot marked MP_PROTO_SLOT inside it is the model's per-instance
 * runtime retarget (Object.setPrototypeOf) */
int is_carrier_target(MValue v) {
    return m_is_arr(v) || m_is_promise(v) || m_is_typedarray(v) ||
           m_is_arraybuffer(v) || m_is_dataview(v);
}

static MValue to_object_concat(VM* vm, MValue v) {
    /* spec ToObject: objects pass through; primitives box to their
     * kind wrapper (boxes); null/undefined refuse loudly */
    if (v == M_UNDEFINED || v == M_NULL || v == M_HOLE)
        m_throw_named(vm, "TypeError", "Cannot convert undefined or null to object");
    if (m_is_string(v) || m_is_number(v) || m_is_bool(v) || m_is_sym(v))
        return m_box_primitive(vm, v);
    return v; /* every object kind passes through */
}

/* ArraySpeciesCreate(originalArray, length) — the ES2020 law:
 * IsArray(originalArray) false → fresh plain array; else
 * Get(originalArray, "constructor") (an own poisoned getter throws raw,
 * the species-poisoned rows); IsConstructor(C) → Set C :=
 * Get(C, @@species) (abrupt propagates raw; null → undefined);
 * undefined → fresh plain array; !IsConstructor(C) → TypeError;
 * else Construct(C, « length ») — the construct failure's abrupt
 * travels to the caller via *threw (the species-abrupt rows). */
static MValue array_species_create(VM* vm, MValue original, double length,
                                   int* threw, MValue* err) {
    /* ArrayCreate's own law: length > 2^32-1 is a RangeError (the
     * create-non-array-invalid-len row — thrown during array creation,
     * before any Set/define fires) */
    if (length > 4294967295.0) {
        *threw = 1;
        *err = m_error_value(vm, "RangeError", "Invalid array length");
        return M_UNDEFINED;
    }
    MArray* def = m_array_new();
    if (length > 0) m_array_resize(def, (uint32_t)length);
    MValue defv = m_arr_value(def);
    if (!m_is_arr(original))
        return defv;
    MValue C = get_prop_key(vm, original,
                            m_ptr_value(m_string_ascii("constructor")));
    /* spec: if Type(C) is Object, set C to ? Get(C, @@species)
     * (an own poisoned getter throws raw); null → undefined */
    if (spec_is_object(C)) {
        MValue sk = sym_boot_symbol(vm, "species");
        MValue S = sk == M_UNDEFINED ? M_UNDEFINED : get_prop_key(vm, C, sk);
        if (S == M_NULL) S = M_UNDEFINED;
        C = S;
    }
    if (C == M_UNDEFINED)
        return defv;
    if (!m_is_constructor(vm, C)) {
        *threw = 1;
        *err = m_error_value(vm, "TypeError",
            "object.constructor[Symbol.species] is not a constructor");
        return M_UNDEFINED;
    }
    MValue larg[1] = { m_number_value(length) };
    MValue A = m_construct_absorbing(vm, C, larg, 1, threw);
    if (*threw) *err = A; /* the ctor's own abrupt travels (identity kept) */
    return A;
}

/* (the species tier): SpeciesConstructor
 * (spec 7.3.22) — Get(O, "constructor") (accessors fire; an abrupt
 * travels raw per the spec's ? Get) → undefined ⇒ defaultCtor; C
 * present but not Object (null, primitives, Symbol) ⇒ TypeError;
 * Get(C, @@species) (abrupt raw) → undefined/null ⇒ defaultCtor;
 * S present but not a constructor ⇒ TypeError. Returns the resolved
 * constructor; on failure stores err in *err, sets *threw and returns
 * M_UNDEFINED. */
MValue species_ctor(VM* vm, MValue O, MValue defaultCtor,
                           int* threw, MValue* err) {
    MValue C = get_prop_key(vm, O,
                            m_ptr_value(m_string_ascii("constructor")));
    if (spec_is_object(C)) {
        MValue sk = sym_boot_symbol(vm, "species");
        MValue S = sk == M_UNDEFINED ? M_UNDEFINED : get_prop_key(vm, C, sk);
        if (S == M_NULL) S = M_UNDEFINED;
        C = S;
    } else if (C != M_UNDEFINED) {
        *threw = 1;
        *err = m_error_value(vm, "TypeError",
            "The .constructor property is not an object");
        return M_UNDEFINED;
    }
    if (C == M_UNDEFINED)
        return defaultCtor;
    if (!m_is_constructor(vm, C)) {
        *threw = 1;
        *err = m_error_value(vm, "TypeError",
            "object.constructor[Symbol.species] is not a constructor");
        return M_UNDEFINED;
    }
    return C;
}
/* TypedArraySpeciesCreate (spec 22.2.4.7): SpeciesConstructor(O,
 * <the intrinsic for O's elemKind>) → Construct(ctor, argList) →
 * the result must be a TypedArray exotic (IsTypedArray) — else
 * TypeError. Absent species reads default to the same-kind intrinsic,
 * exactly as aliasing-free as a fresh ta_new_like mint (the result's
 * kind may differ — writes convert per result kind). */
MValue ta_species_create(VM* vm, MValue exemplar,
                                const MValue* argList, uint32_t argc,
                                int* threw, MValue* err) {
    MTypedArray* ex = m_as_typedarray(exemplar);
    MValue def = M_UNDEFINED;
    {
        int gi = host_global_index(m_ta_kind_name(ex->elemKind));
        if (gi >= 0) def = m_vm_global_at(vm, gi);
    }
    MValue ctor = species_ctor(vm, exemplar, def, threw, err);
    if (ctor == M_UNDEFINED && *threw) return M_UNDEFINED;
    MValue A = m_construct_absorbing(vm, ctor, (MValue*)argList, argc, threw);
    if (*threw) { *err = A; return M_UNDEFINED; }
    /* TypedArrayCreate: ValidateTypedArray (IsTypedArray) then — when
     * argList is a single Number — newTypedArray.[[ArrayLength]] ≥
     * argList[0], else TypeError ("Derived TypedArray constructor
     * created an array which was too small", node-true) */
    if (!m_is_typedarray(A)) {
        *threw = 1;
        *err = m_error_value(vm, "TypeError",
            "species result is not a TypedArray");
        return M_UNDEFINED;
    }
    if (argc == 1 && m_is_number(argList[0])) {
        double want = m_to_number_value(vm, argList[0]);
        if (!isnan(want) && (double)m_as_typedarray(A)->length < want) {
            *threw = 1;
            *err = m_error_value(vm, "TypeError",
                "Derived TypedArray constructor created an array "
                "which was too small");
            return M_UNDEFINED;
        }
    }
    return A;
}
/* TypedArrayCreateSameType (spec, change-array-by-copy): Construct the
 * intrinsic for O's [[TypedArrayName]] — no constructor read, no
 * species read, no length check. Subclasses mint the intrinsic kind
 * (node-true: `new T([1]).with(0,9).constructor === Uint8Array`). */
MValue ta_same_type_create(VM* vm, MValue exemplar,
                                  const MValue* argList, uint32_t argc,
                                  int* threw, MValue* err) {
    MTypedArray* ex = m_as_typedarray(exemplar);
    MValue def = M_UNDEFINED;
    {
        int gi = host_global_index(m_ta_kind_name(ex->elemKind));
        if (gi >= 0) def = m_vm_global_at(vm, gi);
    }
    MValue A = m_construct_absorbing(vm, def, (MValue*)argList, argc, threw);
    if (*threw) { *err = A; return M_UNDEFINED; }
    if (!m_is_typedarray(A)) {
        *threw = 1;
        *err = m_error_value(vm, "TypeError",
            "TypedArrayCreateSameType: intrinsic mint is not a TypedArray");
        return M_UNDEFINED;
    }
    return A;
}

static MValue native_concat(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* spec 23.1.3.2: obj = ToObject(this value) — the receiver boxes
     * (arguments keep their primitives); obj is prepended to the spread
     * walk — each item (receiver first, then the arguments) spreads
     * iff IsConcatSpreadable(item): Get(item, @@isConcatSpreadable),
     * falling back to IsArray(item). The result comes from
     * ArraySpeciesCreate(O, 0) and ends with Set(A, "length", n, true). */
    MValue boxed = to_object_concat(vm, thisv);
    int threw = 0;
    MValue err = M_UNDEFINED;
    MValue A = array_species_create(vm, boxed, 0, &threw, &err);
    if (threw) m_throw(vm, err);
    MValue spreadSym = sym_boot_symbol(vm, "isConcatSpreadable");
    uint64_t nextIndex = 0;
    for (uint32_t pass = 0; pass <= argc; pass++) {
        MValue item = pass == 0 ? boxed : args[pass - 1];
        /* IsConcatSpreadable(item) — Get(@@isConcatSpreadable);
         * a present value decides truthy (null/false included); the
         * IsArray fallback only fires when the Get is undefined */
        int spreadable = 0;
        if (spec_is_object(item)) {
            MValue sp = spreadSym != M_UNDEFINED
                ? get_prop_key(vm, item, spreadSym) : M_UNDEFINED; /* / abrupt propagates */
            spreadable = sp != M_UNDEFINED ? m_truthy(sp) : m_is_arr(item);
        }
        if (!spreadable) {
            if (nextIndex >= 9007199254740991ull)
                m_throw_named(vm, "TypeError",
                              "Cannot add property, exceeding the "
                              "maximum safe integer");
            MValue defErr = M_UNDEFINED;
            if (!fa_define_index(vm, A, (double)nextIndex, item, &defErr))
                m_throw(vm, defErr);
            nextIndex++;
            continue;
        }
        ArrLike S; arrlike_init(vm, item, "concat", &S);
        uint64_t newLen = nextIndex + S.len;
        if (newLen > 9007199254740991ull)
            m_throw_named(vm, "TypeError",
                          "Cannot add property, exceeding the maximum "
                          "safe integer");
        /* spec: for k in [0, len), HasProperty first — absent indices
         * advance n without creating a property (the spread holes
         * ride as absent), present ones are Get'd and defined */
        for (uint64_t j = 0; j < S.len; j++) {
            int exists = 0;
            arrlike_has(vm, &S, j, &exists);
            if (exists) {
                MValue got;
                if (!arrlike_get(vm, &S, j, &got)) got = M_UNDEFINED; /* / Get-absent */
                MValue defErr = M_UNDEFINED;
                if (!fa_define_index(vm, A, (double)nextIndex, got, &defErr))
                    m_throw(vm, defErr);
            }
            nextIndex++;
        }
    }
    /* spec: Set(A, "length", n, true) — the plain-object A carries an
     * own length with the exact attributes (W, non-E, non-C) */
    m_vm_set_prop(vm, A, "length", m_number_value((double)nextIndex));
    return A;
}

static MValue native_reverse(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    if (m_is_string(thisv))
        m_throw_named(vm, "TypeError",
                      "Cannot assign to read only property 'length' of "
                      "'[object String]'"); /* spec: Set on an immutable string */
    ArrLike A; arrlike_init(vm, thisv, "reverse", &A);
    /* spec 22.1.3.23: snapshot the length once, walk lower/upper pairs,
     * routing every HasProperty/Get/Set/Delete through the live laws —
     * the get_if_present rows demand it (a getter can shrink the length
     * mid-walk; later pairs then see absent indices) */
    uint64_t len = A.len;
    uint64_t middle = len / 2;
    for (uint64_t lower = 0; lower < middle; lower++) {
        uint64_t upper = len - lower - 1;
        int lowerExists = 0, upperExists = 0;
        arrlike_has(vm, &A, lower, &lowerExists);
        MValue lowerValue = M_UNDEFINED;
        if (lowerExists) arrlike_get(vm, &A, lower, &lowerValue);
        arrlike_has(vm, &A, upper, &upperExists);
        MValue upperValue = M_UNDEFINED;
        if (upperExists) arrlike_get(vm, &A, upper, &upperValue);
        if (lowerExists && upperExists) {
            arrlike_set_idx(vm, &A, lower, upperValue);
            arrlike_set_idx(vm, &A, upper, lowerValue);
        } else if (lowerExists) {
            /* spec: !upperExists — DeletePropertyOrThrow(lowerP) first */
            arrlike_delete_idx(vm, &A, lower);
            arrlike_set_idx(vm, &A, upper, lowerValue);
        } else if (upperExists) {
            /* spec: !lowerExists — Set(lowerP, upperValue) then
             * DeletePropertyOrThrow(upperP) */
            arrlike_set_idx(vm, &A, lower, upperValue);
            arrlike_delete_idx(vm, &A, upper);
        }
    }
    return A.self; /* spec returns O (boxed for primitives) */
}

static MValue native_forEach(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    ArrLike A; arrlike_init(vm, thisv, "forEach", &A);
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0];
    MValue thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    for (uint64_t i = 0; i < A.len; i++) {
        MValue v;
        if (!arrlike_get(vm, &A, i, &v)) continue; /* holes are skipped */
        MValue argv[3] = {v, m_number_value((double)i), A.self};
        m_call_value(vm, cb, thisArg, argv, 3);
    }
    return M_UNDEFINED;
}

static MValue native_map(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    ArrLike A; arrlike_init(vm, thisv, "map", &A);
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0];
    MValue thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    /* ArraySpeciesCreate(O, len) — before the callback loop (spec);
     * holes ride as absent props (result props land at index i) */
    MValue boxedMap = A.self;
    int threw = 0;
    MValue err = M_UNDEFINED;
    MValue A2 = array_species_create(vm, boxedMap,
                                     (double)A.len, &threw, &err);
    if (threw) m_throw(vm, err);
    for (uint64_t i = 0; i < A.len; i++) {
        MValue v;
        if (!arrlike_get(vm, &A, i, &v)) continue;
        MValue argv[3] = {v, m_number_value((double)i), A.self};
        MValue r = m_call_value(vm, cb, thisArg, argv, 3);
        MValue defErr = M_UNDEFINED;
        if (!fa_define_index(vm, A2, (double)i, r, &defErr))
            m_throw(vm, defErr);
    }
    m_vm_set_prop(vm, A2, "length", m_number_value((double)A.len));
    return A2;
}

static MValue native_filter(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    ArrLike A; arrlike_init(vm, thisv, "filter", &A);
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0];
    MValue thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    /* run the callbacks first (spec) — then ArraySpeciesCreate(O, count)
     * from the kept tally */
    MArray* kept = m_array_new();
    for (uint64_t i = 0; i < A.len; i++) {
        MValue v;
        if (!arrlike_get(vm, &A, i, &v)) continue; /* absent drops out */
        MValue argv[3] = {v, m_number_value((double)i), A.self};
        if (m_truthy(m_call_value(vm, cb, thisArg, argv, 3)))
            m_array_set(kept, kept->len, v);
    }
    MValue boxedFilter = A.self;
    int threw = 0;
    MValue err = M_UNDEFINED;
    MValue A2 = array_species_create(vm, boxedFilter,
                                     (double)kept->len, &threw, &err);
    if (threw) m_throw(vm, err);
    for (uint32_t k = 0; k < kept->len; k++) {
        MValue defErr = M_UNDEFINED;
        if (!fa_define_index(vm, A2, (double)k, kept->items[k], &defErr))
            m_throw(vm, defErr);
    }
    m_vm_set_prop(vm, A2, "length", m_number_value((double)kept->len));
    return A2;
}

static MValue native_some(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    ArrLike A; arrlike_init(vm, thisv, "some", &A);
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0];
    MValue thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    for (uint64_t i = 0; i < A.len; i++) {
        MValue v;
        if (!arrlike_get(vm, &A, i, &v)) continue;
        MValue argv[3] = {v, m_number_value((double)i), A.self};
        if (m_truthy(m_call_value(vm, cb, thisArg, argv, 3))) return M_TRUE;
    }
    return M_FALSE;
}

static MValue native_every(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    ArrLike A; arrlike_init(vm, thisv, "every", &A);
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0];
    MValue thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    for (uint64_t i = 0; i < A.len; i++) {
        MValue v;
        if (!arrlike_get(vm, &A, i, &v)) continue; /* absent satisfies */
        MValue argv[3] = {v, m_number_value((double)i), A.self};
        if (!m_truthy(m_call_value(vm, cb, thisArg, argv, 3)))
            return M_FALSE;
    }
    return M_TRUE;
}

static MValue native_find(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    ArrLike A; arrlike_init(vm, thisv, "find", &A);
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0];
    MValue thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    for (uint64_t i = 0; i < A.len; i++) {
        MValue v;
        /* (the reliability sweep): V8's find family visits
         * holes — the callback runs for every index with undefined for
         * the missing ones (node 26 probed: [,1,,2].find's predicate
         * runs 4 times; every other callback family skips). The old
         * skip was a silent divergence standing unpinned */
        if (!arrlike_get(vm, &A, i, &v)) v = M_UNDEFINED;
        MValue argv[3] = {v, m_number_value((double)i), A.self};
        if (m_truthy(m_call_value(vm, cb, thisArg, argv, 3))) return v;
    }
    return M_UNDEFINED;
}

static MValue native_findIndex(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    ArrLike A; arrlike_init(vm, thisv, "findIndex", &A);
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0];
    MValue thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    for (uint64_t i = 0; i < A.len; i++) {
        MValue v;
        if (!arrlike_get(vm, &A, i, &v)) v = M_UNDEFINED; /*   */
        MValue argv[3] = {v, m_number_value((double)i), A.self};
        if (m_truthy(m_call_value(vm, cb, thisArg, argv, 3)))
            return m_number_value((double)i);
    }
    return m_number_value(-1.0);
}

static MValue native_reduce(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    ArrLike A; arrlike_init(vm, thisv, "reduce", &A);
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0];
    uint64_t i = 0;
    MValue acc;
    if (argc > 1) {
        acc = args[1];
    } else {
        while (i < A.len && !arrlike_get(vm, &A, i, &acc)) i++;
        if (i >= A.len) {
            m_throw_named(vm, "TypeError",
                          "Reduce of empty array with no initial value");
            return M_UNDEFINED;
        }
        i++;
    }
    for (; i < A.len; i++) {
        MValue v;
        if (!arrlike_get(vm, &A, i, &v)) continue;
        MValue argv[4] = {acc, v, m_number_value((double)i), A.self};
        acc = m_call_value(vm, cb, M_UNDEFINED, argv, 4);
    }
    return acc;
}

static MValue native_reduce_right(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    ArrLike A; arrlike_init(vm, thisv, "reduceRight", &A);
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0];
    int64_t i = (int64_t)A.len - 1;
    MValue acc;
    if (argc > 1) {
        acc = args[1];
    } else {
        while (i >= 0 && !arrlike_get(vm, &A, (uint64_t)i, &acc)) i--;
        if (i < 0) {
            m_throw_named(vm, "TypeError",
                          "Reduce of empty array with no initial value");
            return M_UNDEFINED;
        }
        i--;
    }
    for (; i >= 0; i--) {
        MValue v;
        if (!arrlike_get(vm, &A, (uint64_t)i, &v)) continue;
        MValue argv[4] = {acc, v, m_number_value((double)i), A.self};
        acc = m_call_value(vm, cb, M_UNDEFINED, argv, 4);
    }
    return acc;
}

/* splice (spec): clamped start/deleteCount, inserted items; the removed
 * array keeps the receiver's presence (holes ride as holes) */
static MValue native_splice(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_arr(thisv)) {
        /* the generic arm (spec IsArrayLike): the create-non-array-
         * invalid-len row — ArrayCreate(delCount) must throw RangeError
         * before any Set/Delete fires (the length setter never runs) */
        ArrLike A; arrlike_init(vm, thisv, "splice", &A);
        uint64_t len = A.len;
        double relStart = argc > 0 ? m_to_number_value(vm, args[0]) : 0;
        relStart = trunc(isnan(relStart) ? 0 : relStart);
        if (relStart < 0) relStart += (double)len;
        if (relStart < 0) relStart = 0;
        if (relStart > (double)len) relStart = (double)len;
        uint64_t start = (uint64_t)relStart;
        uint64_t dc;
        if (argc >= 2) {
            double d = m_to_number_value(vm, args[1]);
            d = trunc(isnan(d) ? 0 : d);
            if (d < 0) d = 0;
            if (d > (double)(len - start)) d = (double)(len - start);
            dc = (uint64_t)d;
        } else if (argc == 1) {
            dc = len - start;
        } else {
            dc = 0;
        }
        uint64_t insCount = argc > 2 ? argc - 2 : 0;
        uint64_t newLen = len + insCount - dc;
        if (newLen > 9007199254740991ull)
            m_throw_named(vm, "TypeError",
                          "Cannot add property, exceeding the maximum "
                          "safe integer");
        /* ArraySpeciesCreate(O, deleteCount) — the removed-elements
         * array (spec); holes ride as absent props */
        int threw = 0;
        MValue err = M_UNDEFINED;
        MValue removedV = array_species_create(vm, A.self,
                                               (double)dc, &threw, &err);
        if (threw) m_throw(vm, err);
        for (uint64_t k = 0; k < dc; k++) {
            MValue v;
            if (!arrlike_get(vm, &A, start + k, &v)) continue; /* hole rides */
            MValue defErr = M_UNDEFINED;
            if (!fa_define_index(vm, removedV, (double)k, v, &defErr))
                m_throw(vm, defErr);
        }
        m_vm_set_prop(vm, removedV, "length", m_number_value((double)dc));
        /* the shift — right or left, per the spec's two loops */
        if (insCount == dc) {
            /* node's same-count shortcut: no tail moves at all */
        } else if (insCount > dc) {
            for (uint64_t k = len - start; k-- > 0;) {
                uint64_t from = start + dc + k;
                uint64_t to = from + (insCount - dc);
                int present = 0;
                arrlike_has(vm, &A, from, &present);
                if (present) {
                    MValue v;
                    arrlike_get(vm, &A, from, &v);
                    arrlike_set_idx(vm, &A, to, v);
                } else {
                    arrlike_delete_idx(vm, &A, to);
                }
            }
        } else {
            for (uint64_t k = 0; k < len - start - dc; k++) {
                uint64_t from = start + dc + k;
                uint64_t to = from - (dc - insCount);
                int present = 0;
                arrlike_has(vm, &A, from, &present);
                if (present) {
                    MValue v;
                    arrlike_get(vm, &A, from, &v);
                    arrlike_set_idx(vm, &A, to, v);
                } else {
                    arrlike_delete_idx(vm, &A, to);
                }
            }
        }
        for (uint64_t k = 0; k < insCount; k++)
            arrlike_set_idx(vm, &A, start + k, args[2 + k]);
        /* spec: the trailing indices [newLen, len) are deleted before
         * the length write (newLen < len only in the shrink case) */
        for (uint64_t k = len; k-- > newLen;)
            arrlike_delete_idx(vm, &A, k);
        set_index(vm, A.obj ? m_obj_value(A.obj) : A.self,
                  m_ptr_value(m_string_ascii("length")),
                  m_number_value((double)newLen));
        return removedV;
    }
if (!m_is_arr(thisv)) m_throw_named(vm, "TypeError", " Array.prototype.splice on non-array");
    MArray* a = m_as_arr(thisv);
    double dlen = (double)a->len;
    double relStart = argc > 0 ? m_to_number_value(vm, args[0]) : 0;
    relStart = trunc(isnan(relStart) ? 0 : relStart);
    if (relStart < 0) relStart += dlen;
    if (relStart < 0) relStart = 0;
    if (relStart > dlen) relStart = dlen;
    double dc;
    if (argc >= 2) {
        dc = m_to_number_value(vm, args[1]);
        dc = trunc(isnan(dc) ? 0 : dc);
        if (dc < 0) dc = 0;
        if (dc > dlen - relStart) dc = dlen - relStart;
    } else {
        dc = dlen - relStart; /* one arg: delete the whole tail */
    }
    uint32_t start = (uint32_t)relStart, del = (uint32_t)dc;
    uint32_t insCount = argc > 2 ? argc - 2 : 0;
    uint32_t newLen0 = (uint32_t)(a->len - del + insCount);
    /* spec order: the length write happens only at the end — but a
     * frozen length must refuse any splice that changes it, before a
     * single element moves (the S15.4.4.12_A6.1_T2 row) */
    if (a->lenRO && newLen0 != a->len)
        m_throw_named(vm, "TypeError",
                      "Cannot assign to read only property 'length' of "
                      "'[object Array]'");
    if (a->noExtend && (insCount > del || newLen0 > a->len))
        m_throw_named(vm, "TypeError",
                      "Cannot add property %u, object is not extensible",
                      a->len);
    if (a->noExtend && del && a->idxAttrs) {
        /* deleted elements must be configurable (sealed/frozen) */
        for (uint32_t k = 0; k < del; k++) {
            uint32_t ix = start + k;
            char ib[16];
            arr_index_count(ib, sizeof ib, ix);
            MValue kv = m_ptr_value(m_string_ascii(ib));
            int isAccK = 0;
            uint8_t at = a->idxAttrs
                ? m_object_own_attrs(a->idxAttrs, kv, &isAccK) : 0;
            if ((m_object_find(a->idxAttrs, kv) || isAccK) &&
                !(at & MP_CONFIGURABLE))
                m_throw_named(vm, "TypeError",
                              "Cannot delete property '%s' of "
                              "[object Array]", ib);
        }
    }
    /* ArraySpeciesCreate(O, deleteCount) — spec: the removed-elements
     * array; holes ride as absent props (accessor-defined indices
     * answer through the full ArrLike law) */
    ArrLike RA; arrlike_init(vm, thisv, "splice", &RA);
    int threw2 = 0;
    MValue err2 = M_UNDEFINED;
    MValue removedV = array_species_create(vm, thisv,
                                           (double)del, &threw2, &err2);
    if (threw2) m_throw(vm, err2);
    for (uint32_t k = 0; k < del; k++) {
        MValue v;
        if (!arrlike_get(vm, &RA, start + k, &v)) continue; /* hole rides */
        MValue defErr = M_UNDEFINED;
        if (!fa_define_index(vm, removedV, (double)k, v, &defErr))
            m_throw(vm, defErr);
    }
    m_vm_set_prop(vm, removedV, "length", m_number_value((double)del));
    uint32_t tail = a->len - start - del;
    uint32_t newLen = (uint32_t)(a->len - del + insCount);
    if (insCount != del) {
        m_array_resize(a, newLen);
        if (del > insCount && tail)
            memmove(a->items + start + insCount, a->items + start + del,
                    (size_t)tail * sizeof(MValue));
        a->len = newLen > a->len ? newLen : a->len;
    }
    a->len = newLen;
    if (insCount > del) {
        /* growth already resized; bring the tail forward (holes ride) */
        if (tail)
            memmove(a->items + start + insCount, a->items + start + del,
                    (size_t)tail * sizeof(MValue));
    }
    for (uint32_t k = 0; k < insCount; k++)
        a->items[start + k] = args[2 + k];
    return removedV;
}

/* stable merge sort using the callback (or ToString comparison) */
static int sort_cmp(VM* vm, MValue cb, MValue x, MValue y) {
    if (m_is_fn(cb)) {
        MValue argv[2] = {x, y};
        MValue r = m_call_value(vm, cb, M_UNDEFINED, argv, 2);
        double d = m_to_number_value(vm, r);
        return d < 0 ? -1 : d > 0 ? 1 : 0;
    }
    /* spec SortCompare: both operands ToString every comparison (the
     * identical-elements rows demand user toString fires; abrupts
     * propagate raw through the unwind) */
    MString* xs = m_as_string(m_vm_to_string(vm, x));
    MString* ys = m_as_string(m_vm_to_string(vm, y));
    if (m_string_less(xs, ys)) return -1;
    if (m_string_less(ys, xs)) return 1;
    return 0;
}

static void merge_sort(VM* vm, MValue cb, MValue* items, MValue* tmp,
                       uint32_t lo, uint32_t hi) {
    if (hi - lo < 2) return;
    uint32_t mid = lo + (hi - lo) / 2;
    merge_sort(vm, cb, items, tmp, lo, mid);
    merge_sort(vm, cb, items, tmp, mid, hi);
    uint32_t i = lo, j = mid, k = lo;
    while (i < mid && j < hi)
        tmp[k++] = sort_cmp(vm, cb, items[i], items[j]) <= 0 ? items[i++] : items[j++];
    while (i < mid) tmp[k++] = items[i++];
    while (j < hi) tmp[k++] = items[j++];
    for (k = lo; k < hi; k++) items[k] = tmp[k];
}

static MValue native_sort(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* spec 23.2.4.3 SortIndexedProperties (ES2019's precise sort law):
     * ToObject; ToLength(? Get("length")); collect items through live
     * HasProperty + Get (holes excluded — the defined values shift);
     * sort with SortCompare semantics (stable); write back through
     * ordinary Set (fire; accessor pairs fire, read-only/getter-only
     * throw); DeletePropertyOrThrow for the tail indices. Accessors
     * fire throughout, and mutations made during the Get phase (push,
     * pop, set another index, shrink/grow length) are honored per the
     * live queries — the precise-getter/setter rows pin it. The
     * receiver is any Object/function/primitive (ToObject boxes);
     * null/undefined throw TypeError. */
    /* IsCallable(comparefn) is observed before any access on the
     * receiver (the poisoned-length object pins it) */
    MValue cb = (argc > 0 && m_is_fn(args[0])) ? args[0] : M_UNDEFINED;
    if (argc > 0 && !m_is_fn(args[0]) && args[0] != M_UNDEFINED)
        m_throw_named(vm, "TypeError",
                      "The comparison function must be either a "
                      "function or undefined: %s",
                      m_str_utf8dup(m_value_string(args[0])));
    ArrLike A;
    arrlike_init(vm, thisv, "sort", &A);
    uint64_t aLen = A.len;
    MValue* vals = malloc(sizeof(MValue) * (size_t)(aLen ? aLen : 1));
    if (!vals) m_fatal("out of memory");
    /* step 3-5: collect via live HasProperty/Get */
    uint32_t itemCount = 0;
    for (uint64_t k = 0; k < aLen; k++) {
        int present = 0;
        arrlike_has(vm, &A, k, &present);
        if (!present) continue;
        MValue v;
        arrlike_get(vm, &A, k, &v);
        vals[itemCount++] = v;
    }
    /* SortCompare law: undefineds sort last without invoking the
     * comparator — split defined/undefined, sort defined stably,
     * rejoin */
    uint32_t nDefined = 0, nUndef = 0;
    MValue* defined = malloc(sizeof(MValue) * (size_t)(itemCount ? itemCount : 1));
    if (!defined) m_fatal("out of memory");
    for (uint32_t i = 0; i < itemCount; i++) {
        if (vals[i] == M_UNDEFINED) nUndef++;
        else defined[nDefined++] = vals[i];
    }
    if (nDefined > 1) {
        MValue* tmp = malloc(sizeof(MValue) * (size_t)nDefined);
        if (!tmp) m_fatal("out of memory");
        merge_sort(vm, cb, defined, tmp, 0, nDefined);
        free(tmp);
    }
    uint32_t w = 0;
    for (uint32_t k = 0; k < nDefined; k++) vals[w++] = defined[k];
    free(defined);
    for (uint32_t k = 0; k < nUndef; k++) vals[w++] = M_UNDEFINED;
    /* step 9: write back (CreateDataPropertyOrThrow — ordinary Set) */
    for (uint32_t j = 0; j < itemCount; j++)
        arrlike_set_idx(vm, &A, j, vals[j]);
    free(vals);
    /* step 10: DeletePropertyOrThrow for the tail */
    for (uint64_t j = itemCount; j < aLen; j++)
        arrlike_delete_idx(vm, &A, j);
    return A.self;
}

/* — the inclusive Array additions: at (relative index), fill,
 * copyWithin (value memmove per spec shapes), flat/flatMap (bounded
 * depth recursion over array elements), of — every one node-diffed — */
static MValue native_array_at(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    ArrLike A; arrlike_init(vm, thisv, "at", &A);
    double d = argc > 0 ? m_to_number_value(vm, args[0]) : 0;
    d = trunc(d);
    if (isnan(d)) d = 0;
    double k = d < 0 ? (double)A.len + d : d;
    if (!(k >= 0) || k >= (double)A.len) return M_UNDEFINED;
    MValue v;
    (void)arrlike_get(vm, &A, (uint64_t)k, &v);
    return v;
}
/* — the ES2023 copy-method family,
 * node-oracle pinned in test/reliability.js — every one reads entirely
 * through the ArrLike generic machinery, so array-likes work like in
 * node; holes read as present undefined (CreateDataPropertyOrThrow, the
 * with/toReversed/toSorted/toSpliced law); the original receiver is
 * never touched — a fresh array returns — */
static MValue native_find_last(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    ArrLike A; arrlike_init(vm, thisv, "findLast", &A);
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0];
    MValue thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    for (int64_t i = (int64_t)A.len - 1; i >= 0; i--) {
        MValue v;
        if (!arrlike_get(vm, &A, (uint64_t)i, &v)) v = M_UNDEFINED; /* V8: holes visited */
        MValue argv[3] = {v, m_number_value((double)i), A.self};
        if (m_truthy(m_call_value(vm, cb, thisArg, argv, 3))) return v;
    }
    return M_UNDEFINED;
}

static MValue native_find_last_index(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    ArrLike A; arrlike_init(vm, thisv, "findLastIndex", &A);
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0];
    MValue thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    for (int64_t i = (int64_t)A.len - 1; i >= 0; i--) {
        MValue v;
        if (!arrlike_get(vm, &A, (uint64_t)i, &v)) v = M_UNDEFINED;
        MValue argv[3] = {v, m_number_value((double)i), A.self};
        if (m_truthy(m_call_value(vm, cb, thisArg, argv, 3)))
            return m_number_value((double)i);
    }
    return m_number_value(-1.0);
}

static MValue native_array_with(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    ArrLike A; arrlike_init(vm, thisv, "with", &A);
    double d = argc > 0 ? m_to_number_value(vm, args[0]) : 0;
    d = trunc(d);
    if (isnan(d)) d = 0;
    double k = d < 0 ? (double)A.len + d : d;
    if (!(k >= 0) || k >= (double)A.len)
        m_throw_named(vm, "RangeError",
                      "Invalid index : %s",
                      m_str_utf8dup(m_number_string(d))); /* V8's spacing */
    MValue repl = argc > 1 ? args[1] : M_UNDEFINED;
    MArray* r = m_array_new();
    arrlike_result_resize(vm, r, A.len);
    for (uint64_t i = 0; i < A.len; i++) {
        /* the replaced index is not read — spec sec-array.prototype.
           with: the replacement value is placed without a Get */
        if (i == (uint64_t)k) { r->items[i] = repl; continue; }
        MValue v;
        if (!arrlike_get(vm, &A, i, &v)) v = M_UNDEFINED; /* present */
        r->items[i] = v;
    }
    return m_arr_value(r);
}

static MValue native_array_to_reversed(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    (void)args; (void)argc;
    ArrLike A; arrlike_init(vm, thisv, "toReversed", &A);
    MArray* r = m_array_new();
    arrlike_result_resize(vm, r, A.len);
    /* spec ReverseArray: read from = len-1 down to 0 — an accessor
     * that mutates the receiver mid-pass observes the reads in the
     * spec's order (row: toReversed/length-decreased-while-iterating) */
    for (uint64_t i = 0; i < A.len; i++) {
        uint64_t from = A.len - 1 - i;
        MValue v;
        if (!arrlike_get(vm, &A, from, &v)) v = M_UNDEFINED;
        r->items[i] = v;
    }
    return m_arr_value(r);
}

static MValue native_array_to_sorted(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    ArrLike A; arrlike_init(vm, thisv, "toSorted", &A);
    MValue cb = (argc > 0 && m_is_fn(args[0])) ? args[0] : M_UNDEFINED;
    if (argc > 0 && !m_is_fn(args[0]) && args[0] != M_UNDEFINED)
        m_throw_named(vm, "TypeError",
                      "The comparison function must be either a "
                      "function or undefined: %s",
                      m_str_utf8dup(m_value_string(args[0])));
    if (A.len > 4294967295ull)
        m_throw_named(vm, "RangeError", "Invalid array length");
    if (!A.len) return m_arr_value(m_array_new());
    MValue* vals = malloc(sizeof(MValue) * (size_t)A.len);
    if (!vals) m_fatal("out of memory");
    uint32_t nDefined = 0, nUndef = 0;
    for (uint64_t i = 0; i < A.len; i++) {
        MValue v;
        if (!arrlike_get(vm, &A, i, &v)) v = M_UNDEFINED; /* holes become present */
        if (v == M_UNDEFINED) nUndef++;
        else vals[nDefined++] = v;
    }
    if (nDefined > 1) {
        MValue* tmp = malloc(sizeof(MValue) * (size_t)nDefined);
        if (!tmp) m_fatal("out of memory");
        merge_sort(vm, cb, vals, tmp, 0, nDefined);
        free(tmp);
    }
    MArray* r = m_array_new();
    arrlike_result_resize(vm, r, A.len);
    uint32_t w = 0;
    for (uint32_t k = 0; k < nDefined; k++) r->items[w++] = vals[k];
    for (uint32_t k = 0; k < nUndef; k++) r->items[w++] = M_UNDEFINED;
    free(vals);
    return m_arr_value(r);
}

static MValue native_array_to_spliced(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    ArrLike A; arrlike_init(vm, thisv, "toSpliced", &A);
    double dlen = (double)A.len;
    double relStart = argc > 0 ? m_to_number_value(vm, args[0]) : 0;
    relStart = trunc(isnan(relStart) ? 0 : relStart);
    if (relStart < 0) relStart += dlen;
    if (relStart < 0) relStart = 0;
    if (relStart > dlen) relStart = dlen;
    double dc;
    if (argc >= 2) {
        dc = m_to_number_value(vm, args[1]);
        dc = trunc(isnan(dc) ? 0 : dc);
        if (dc < 0) dc = 0;
        if (dc > dlen - relStart) dc = dlen - relStart;
    } else if (argc == 1) {
        dc = dlen - relStart;
    } else {
        dc = 0; /* zero args: remove nothing (V8's table probed) */
    }
    uint64_t start = (uint64_t)relStart, del = (uint64_t)dc;
    uint64_t insCount = argc > 2 ? (uint64_t)(argc - 2) : 0;
    MArray* r = m_array_new();
    /* spec sec-array.prototype.tospliced: ArrayCreate(F(newLen)) —
     * newLen > 2**53-1 is a TypeError; newLen > 2**32-1 is a RangeError;
     * both fire before a single element is read (the Get-throwing rows) */
    /* newLen > 2**53-1 is a TypeError first (spec step 12), then
     * ArrayCreate's length > 2**32-1 is a RangeError (step 13) */
    if (A.len - del + insCount > 9007199254740991ull)
        m_throw_named(vm, "TypeError", "Invalid array length");
    if (A.len - del + insCount > 4294967295ull)
        m_throw_named(vm, "RangeError", "Invalid array length");
    m_array_resize(r, (uint32_t)(A.len - del + insCount));
    uint32_t w = 0;
    for (uint32_t i = 0; i < start; i++) {
        MValue v;
        if (!arrlike_get(vm, &A, i, &v)) v = M_UNDEFINED;
        r->items[w++] = v;
    }
    for (uint32_t k = 0; k < insCount; k++) r->items[w++] = args[2 + k];
    for (uint64_t i = start + del; i < A.len; i++) {
        MValue v;
        if (!arrlike_get(vm, &A, i, &v)) v = M_UNDEFINED;
        r->items[w++] = v;
    }
    return m_arr_value(r);
}

static MValue native_array_fill(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* spec: ToObject then LengthOfArrayLike before the value coercion —
     * the length read (and any abrupt from it) happens first */
    ArrLike A; arrlike_init(vm, thisv, "fill", &A);
    MValue v = argc > 0 ? args[0] : M_UNDEFINED;
    double ds = argc > 1 ? m_to_number_value(vm, args[1]) : 0;
    double de = argc > 2 && args[2] != M_UNDEFINED ? m_to_number_value(vm, args[2])
                                                   : (double)A.len;
    ds = trunc(isnan(ds) ? 0 : ds);
    de = trunc(isnan(de) ? 0 : de);
    if (ds < 0) ds += (double)A.len;
    if (de < 0) de += (double)A.len;
    uint64_t from = ds < 0 ? 0 : (ds > (double)A.len ? A.len : (uint64_t)trunc(ds));
    uint64_t to = de < 0 ? 0 : (de > (double)A.len ? A.len : (uint64_t)trunc(de));
    for (uint64_t i = from; i < to; i++) arrlike_set_idx(vm, &A, i, v);
    return A.self;
}
static MValue native_copy_within(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* spec: ToObject then LengthOfArrayLike before the argument
     * coercions — an abrupt from the length read propagates before any
     * coercion side effect can run */
    ArrLike A; arrlike_init(vm, thisv, "copyWithin", &A);
    uint64_t len = A.len;
    double dt = argc > 0 ? m_to_number_value(vm, args[0]) : 0;
    double ds = argc > 1 ? m_to_number_value(vm, args[1]) : 0;
    double de = argc > 2 && args[2] != M_UNDEFINED ? m_to_number_value(vm, args[2])
                                                   : (double)len;
    dt = trunc(isnan(dt) ? 0 : dt);
    ds = trunc(isnan(ds) ? 0 : ds);
    de = trunc(isnan(de) ? 0 : de);
    if (dt < 0) dt += (double)len;
    if (ds < 0) ds += (double)len;
    if (de < 0) de += (double)len;
    if (dt < 0) dt = 0;
    if (ds < 0) ds = 0;
    if (de < 0) de = 0;
    if (dt > (double)len) dt = (double)len;
    if (ds > (double)len) ds = (double)len;
    if (de > (double)len) de = (double)len;
    uint64_t t = (uint64_t)trunc(dt), st = (uint64_t)trunc(ds), e = (uint64_t)trunc(de);
    if (st >= e) return A.self;
    uint64_t n = e - st;
    if (t + n > len) n = len - t;
    /* the element loop: HasProperty per slot, Get when present,
     * Set when present (extends as spec), Delete otherwise (never
     * extends) — holes round-trip correctly; generic receivers ride
     * the arrlike helpers (a missing source slot deletes the target) */
    if (t <= st) {
        for (uint64_t k = 0; k < n; k++) {
            uint64_t from = st + k, to = t + k;
            MValue fv;
            if (arrlike_get(vm, &A, from, &fv))
                arrlike_set_idx(vm, &A, to, fv);
            else if (A.arr) { if (to < A.arr->len) A.arr->items[to] = M_HOLE; } /* delete never extends */
            else arrlike_delete_idx(vm, &A, to);
        }
    } else {
        for (uint64_t k = n; k > 0; k--) {
            uint64_t from = st + k - 1, to = t + k - 1;
            MValue fv;
            if (arrlike_get(vm, &A, from, &fv))
                arrlike_set_idx(vm, &A, to, fv);
            else if (A.arr) { if (to < A.arr->len) A.arr->items[to] = M_HOLE; } /* delete never extends */
            else arrlike_delete_idx(vm, &A, to);
        }
    }
    return A.self;
}
/* FlattenIntoArray — the spec walk. The top-level caller builds the
 * source ArrLike once (sourceLen was already read before entry) —
 * nested sources are mikro arrays (arrlike_init's m_is_arr arm — zero
 * user-visible reads). */
#define FLATTEN_NEST_MAX 4096
static uint64_t flatten_into(VM* vm, MValue A, MValue source, uint64_t sourceLen,
                             uint64_t targetIndex, double depth,
                             MValue mapper, MValue thisArg,
                             int hasMapper, ArrLike S, uint32_t nest) {
    for (uint64_t sourceIndex = 0; sourceIndex < sourceLen; sourceIndex++) {
        int exists = 0;
        arrlike_has(vm, &S, sourceIndex, &exists);
        if (!exists) continue;
        MValue v;
        if (!arrlike_get(vm, &S, sourceIndex, &v)) v = M_UNDEFINED; /* / Get-absent */
        if (hasMapper) {
            MValue argv[3] = { v, m_number_value((double)sourceIndex), source };
            v = m_call_value(vm, mapper, thisArg, argv, 3); /* abrupt propagates */
        }
        int shouldFlatten = depth > 0 && m_is_arr(v);
        if (shouldFlatten) {
            if (nest >= FLATTEN_NEST_MAX)
                m_throw_named(vm, "RangeError",
                              "Maximum call stack size exceeded");
            ArrLike ES;
            arrlike_init(vm, v, "flat", &ES);
            targetIndex = flatten_into(vm, A, v, ES.len, targetIndex,
                                       depth - 1, M_UNDEFINED,
                                       M_UNDEFINED, 0, ES, nest + 1);
        } else {
            if (targetIndex >= 9007199254740991ull)
                m_throw_named(vm, "TypeError",
                              "Cannot add property, exceeding the "
                              "maximum safe integer");
            MValue defErr = M_UNDEFINED;
            if (!fa_define_index(vm, A, (double)targetIndex, v, &defErr))
                m_throw(vm, defErr);
            targetIndex++;
        }
    }
    return targetIndex;
}
static MValue native_array_flat(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* spec: O = ? ToObject(this value) — array-like receivers work */
    MValue O = to_object_concat(vm, thisv);
    ArrLike S;
    arrlike_init(vm, O, "flat", &S);
    uint64_t sourceLen = S.len;
    double d = argc > 0 && args[0] != M_UNDEFINED
                   ? m_to_number_value(vm, args[0]) : 1;
    d = trunc(isnan(d) ? 0 : d);
    if (d < 0) d = 0;
    /* depth may be Infinity — flatten_into caps native recursion
     * (FLATTEN_NEST_MAX) and throws RangeError past it */
    int threw = 0;
    MValue err = M_UNDEFINED;
    MValue A = array_species_create(vm, O, 0, &threw, &err);
    if (threw) m_throw(vm, err);
    uint64_t targetIndex = flatten_into(vm, A, O, sourceLen, 0, d,
                                        M_UNDEFINED, M_UNDEFINED, 0, S, 0);
    /* spec: Set(A, "length", n, true) — visible for constructed targets */
    m_vm_set_prop(vm, A, "length", m_number_value((double)targetIndex));
    return A;
}
static MValue native_array_flat_map(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* spec: O = ? ToObject(this value) */
    MValue O = to_object_concat(vm, thisv);
    ArrLike S;
    arrlike_init(vm, O, "flatMap", &S);
    uint64_t sourceLen = S.len;
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0];
    MValue thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    int threw = 0;
    MValue err = M_UNDEFINED;
    MValue A = array_species_create(vm, O, 0, &threw, &err);
    if (threw) m_throw(vm, err);
    uint64_t targetIndex = flatten_into(vm, A, O, sourceLen, 0, 1,
                                        cb, thisArg, 1, S, 0);
    /* spec: Set(A, "length", n, true) — visible for constructed targets */
    m_vm_set_prop(vm, A, "length", m_number_value((double)targetIndex));
    return A;
}
/* forward decls — the fromAsync tier's CreateDataPropertyOrThrow and
 * close-on-abrupt helpers, shared with the sync from/of rewrites */

MValue native_array_of(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* spec 23.1.2.4 Array.of (...items ):
     * len = argc; ctor = this; if IsConstructor(ctor) A = ? Construct(     * ctor, « F(len) ») else A = ? ArrayCreate(len); k = 0; repeat
     * while k < len: ? CreateDataPropertyOrThrow(A, ToString(k),
     * items[k]); k++; ? Set(A, "length", F(len), true); return A.
     * Any abrupt propagates with identity (no iterator involved). */
    MValue array;
    if (m_is_constructor(vm, thisv)) {
        int threw = 0;
        MValue larg[1] = { m_number_value((double)argc) };
        array = m_construct_absorbing(vm, thisv, larg, 1, &threw);
        if (threw) m_throw(vm, array);
    } else {
        MArray* r = m_array_new();
        m_array_resize(r, argc);
        array = m_arr_value(r);
    }
    for (uint32_t i = 0; i < argc; i++) {
        MValue err = M_UNDEFINED;
        if (!fa_define_index(vm, array, (double)i, args[i], &err))
            m_throw(vm, err);
    }
    m_vm_set_prop(vm, array, "length",
                  m_number_value((double)argc));
    return array;
}

/* Object.is — SameValue: NaN === NaN, +0 and -0 distinct */
MValue native_object_is(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    MValue a = argc >= 1 ? args[0] : M_UNDEFINED;
    MValue b = argc >= 2 ? args[1] : M_UNDEFINED;
    if (m_is_number(a) && m_is_number(b)) {
        double x = m_as_double(a), y = m_as_double(b);
        if (isnan(x) && isnan(y)) return M_TRUE;
        if (x == 0.0 && y == 0.0)
            return signbit(x) == signbit(y) ? M_TRUE : M_FALSE;
        return x == y ? M_TRUE : M_FALSE;
    }
    if (m_is_string(a) && m_is_string(b))
        return m_string_eq(m_as_string(a), m_as_string(b)) ? M_TRUE : M_FALSE;
    return a == b ? M_TRUE : M_FALSE;
}

/* the Array constructor: call and construct share one native (the OP_NEW
 * path passes the native's return through — the fresh shape object is
 * ignored and the array is the constructed value). One numeric arg is a
 * length (ToUint32-exact, else V8's RangeError), everything else makes a
 * dense element list */
static MValue native_array_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    MArray* a = m_array_new();
    if (argc == 1 && m_is_number(args[0])) {
        /* range-check first: (uint32_t) of a negative/NaN double is ub
         * the sanitizer battery caught; node truth keeps -0 in (len 0) */
        double d = m_as_double(args[0]);
        if (!(d >= 0) || !(d < 4294967296.0) || d != trunc(d))
            m_throw_named(vm, "RangeError", "Invalid array length");
        /* mikro arrays cap at ARRAY_MAX_LEN (1e8); node allows larger
         * sparse lengths — this is the ceiling the rest of the profile
         * already enforces, so refuse loudly rather than allocate */
        if (d > (double)ARRAY_MAX_LEN)
            m_throw_named(vm, "RangeError", "Invalid array length");
        m_array_resize(a, (uint32_t)d); /* growth leaves holes (spec) */
        return m_arr_value(a);
    }
    m_array_resize(a, argc);
    for (uint32_t i = 0; i < argc; i++) a->items[i] = args[i];
    return m_arr_value(a);
}

/* forward decl — the mint lives with the intrinsic-iterator faces */

/* spec: Array.prototype.entries/keys/values and the @@iterator mint do
 * ToObject(this value) eagerly — the TypeError throws at the call, not
 * lazily in next() (the t262 this-val rows pin it) */
MValue iter_to_object(VM* vm, MValue thisv, const char* who) {
    if (thisv == M_NULL || thisv == M_UNDEFINED)
        m_throw_named(vm, "TypeError",
                      "%s called on null or undefined", who);
    if (m_is_string(thisv) || m_is_number(thisv) ||
        m_is_bool(thisv) || m_is_sym(thisv))
        return m_box_primitive(vm, thisv);
    return thisv;
}

static MValue native_array_values(VM* vm, MValue thisv, MValue* args,
                                  uint32_t argc) {
    (void)args; (void)argc;
    /* generic over array-likes (spec) — ToObject happens here (call time) */
    MValue rcv = iter_to_object(vm, thisv, "Array.prototype.values");
    return m_obj_value(iter_mint(vm, rcv, 1, 0));
}

static MValue native_array_keys(VM* vm, MValue thisv, MValue* args,
                                uint32_t argc) {
    (void)args; (void)argc;
    /* generic over array-likes (spec) — ToObject happens at call time */
    MValue rcv = iter_to_object(vm, thisv, "Array.prototype.keys");
    return m_obj_value(iter_mint(vm, rcv, 1, 1));
}

static MValue native_array_entries(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    (void)args; (void)argc;
    /* generic over array-likes (spec) — ToObject happens at call time */
    MValue rcv = iter_to_object(vm, thisv, "Array.prototype.entries");
    return m_obj_value(iter_mint(vm, rcv, 1, 2));
}

static const MNativeEntry kArrayNatives[] = {
    {"push", native_push},       {"pop", native_pop},
    {"shift", native_shift},     {"unshift", native_unshift},
    {"toString", native_array_to_string},
    {"toLocaleString", native_array_to_locale_string},
    {"indexOf", native_indexOf}, {"lastIndexOf", native_lastIndexOf},
    {"includes", native_includes}, {"join", native_join},
    {"slice", native_slice},     {"concat", native_concat},
    {"reverse", native_reverse}, {"forEach", native_forEach},
    {"map", native_map},         {"filter", native_filter},
    {"some", native_some},       {"every", native_every},
    {"find", native_find},       {"findIndex", native_findIndex},
    {"reduce", native_reduce},   {"reduceRight", native_reduce_right},
    {"sort", native_sort},       {"splice", native_splice},
    {"at", native_array_at},     {"fill", native_array_fill},
    {"copyWithin", native_copy_within},
    {"flat", native_array_flat}, {"flatMap", native_array_flat_map},
    /* (the reliability sweep): the findLast pair (the V8
     * visits-holes find law) + the ES2023 copy-method quartet */
    {"findLast", native_find_last}, {"findLastIndex", native_find_last_index},
    {"with", native_array_with}, {"toSorted", native_array_to_sorted},
    {"toReversed", native_array_to_reversed},
    {"toSpliced", native_array_to_spliced},
    /* (Array.prototype.entries/keys/values): node's order on
     * the prototype is entries, keys, values */
    {"entries", native_array_entries}, {"keys", native_array_keys},
    {"values", native_array_values},
};

const MNativeEntry* m_array_natives(uint32_t* count) {
    *count = sizeof kArrayNatives / sizeof kArrayNatives[0];
    return kArrayNatives;
}

static const MNativeEntry kArrayCtorNatives[] = {
    {"Array", native_array_ctor},
};
const MNativeEntry* m_array_ctor_natives(uint32_t* count) {
    *count = sizeof kArrayCtorNatives / sizeof kArrayCtorNatives[0];
    return kArrayCtorNatives;
}


