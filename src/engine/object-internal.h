/* object-internal.h — non-static helpers shared between the object
 * strata (object.c and the obj-*.c cut files; ).
 * Nothing here is a public face: object.h stays the only header the
 * rest of the tree includes. */
#ifndef MIKRO_OBJECT_INTERNAL_H
#define MIKRO_OBJECT_INTERNAL_H

/* defined with the Date natives; used by clone_deep (structuredClone) */
double date_ms_of(MObject* o);
MValue mint_date(struct VM* vm, MValue thisv, double ms);

/* Date-stratum faces; used by the wrappers region staying in object.c */
int str_index_bounded(MString* p, MString* k);
MString* string_wrapper_str(MValue thisv);

/* RegExp-tier helpers; used by the structuredClone deep-clone */
int is_regexp_obj(struct VM* vm, struct MObject* o);
struct MString* face_rx_source(struct MObject* reObj);
struct MString* regexp_original_flags_string(MValue rx);
MValue native_regexp_ctor(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);

/* the regex tier's byte-world subject bridge (stays in object.c) */
typedef struct {
    char* utf8;
    uint32_t n;       /* byte length */
    uint32_t* toUnits; /* n+1 entries */
} WireSubject;
void wire_init(WireSubject* w, MString* s);
void wire_free(WireSubject* w);
size_t from_lastindex_units(WireSubject* w, MString* s, uint32_t want, int unicodeGet);
int is_regexp_value(struct VM* vm, MValue v);

/* intrinsic-iterator helpers; used by the RegExp string-iterator tier */
MString* iter_state_key(const char* two);
MValue iter_result(MValue value, int done);
int iter_done_get(MObject* it);
void iter_done_set(MObject* it);

/* RegExp-tier faces; used by String statics registry, String.raw and
 * the intrinsic iterator mints staying in object.c */
MValue native_regexp_string_iter_next(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_string_from_char_code(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_string_from_code_point(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
int primitive_object_carrier(MValue v);
struct MObject* shared_regexp_proto(struct VM* vm);
MString* regexp_face_flags_join(unsigned word);

/* String.prototype natives the String registry points at; the registry
 * lives in object.c until the obj-string cut */
MValue native_code_point_at(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_padEnd(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_padStart(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_repeat(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_replace(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_replace_all(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_split(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_str_at(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_str_concat(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_str_search(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_string_match(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_string_match_all(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_trim(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_trim_end(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_trim_start(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);

/* the array-like bridge (stays in object.c); used by String.raw */
typedef struct {
    MArray* arr;   /* the fast path when the receiver is an array */
    MObject* obj;
    MString* str;
    MValue self;
    uint64_t len; /* ToLength ceiling: 2^53 - 1 (near-integer-limit rows) */
} ArrLike;
void arrlike_init(struct VM* vm, MValue thisv, const char* who, ArrLike* a);
int arrlike_get(struct VM* vm, ArrLike* a, uint64_t i, MValue* out);

/* box-primitive (wrappers region, stays in object.c) */
MValue m_box_primitive(struct VM* vm, MValue a);

/* String.prototype toString (wrappers region, stays in object.c) */
MValue native_string_to_string(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_string_value_of(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_string_to_locale_string(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);

/* the this-receiver law for String.prototype natives */
MValue str_this(struct VM* vm, MValue thisv, const char* who);

/* index-printing helper for the array-like tier */
uint32_t arr_index_count(char* ib, size_t cap, uint32_t i);

/* the callback-gate law (array-like stratum's sibling helper) */
void require_callback(struct VM* vm, MValue v);

/* the helper-mint mode tags shared by the staying Iterator tier */
#define IT_MODE_MAP 1
#define IT_MODE_FILTER 2
#define IT_MODE_TAKE 3
#define IT_MODE_DROP 4
#define IT_MODE_FLATMAP 5
#define IT_MODE_CONCAT 6
#define IT_STEP_VALUE 0
#define IT_STEP_DONE 1
#define IT_STEP_THROW 2

/* the built-in iterator natives (registries span children) */
MValue native_iter_self(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_arr_symbol_iterator(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_arr_iter_next(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_set_symbol_iterator(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_set_iter_next(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_map_symbol_iterator(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_map_iter_next(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_str_symbol_iterator(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_str_iter_next(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);

/* the ArrayBuffer external-bytes counter (buffer tier owns; the GC
 * finalizer in object.c decrements on sweep) */
extern size_t sExternalBytes;

/* the iterator-helper bridge (ES2025 helper mints + base64/hex interop;
 * moved to obj-buffer.c; used by the staying Iterator tier) */
int it_is_object_like(MValue v);
int it_is_iterator_instance(struct VM* vm, MValue v);
MValue it_key(const char* two);
MValue it_slot_get(MObject* o, const char* two);
void it_slot_set(MObject* o, const char* two, MValue v);
int it_wrap_of(MObject* o);
int it_helper_of(MObject* o);
MObject* iter_helper_mint(struct VM* vm, MValue src, MValue nm, MValue cb, uint32_t mode, double counter);
MObject* iter_wrap_mint(struct VM* vm, MValue src, MValue nm);
void it_throw_not_callable(struct VM* vm, MValue v);
int it_step_catch(struct VM* vm, MValue src, MValue nm, MValue* valueOut, MValue* caught);
int it_step_catch_c(struct VM* vm, MValue src, MValue nm, MValue* valueOut, MValue* caught, int closeOnAbrupt);
void it_close_normal(struct VM* vm, MValue src);

/* the unhandled-rejection tracker + in-flight capability shared with
 * the GC-integration roots (promise tier owns; GC mark reads) */
typedef struct MUnhandled {
    MPromise* p;
    struct MUnhandled* next;
    int handled;
    int reported; /*   thenable tier: fired at a tick boundary; a
                     later handler still functions and emits the handled-
                     asynchronously warning (node parity) */
} MUnhandled;
extern MUnhandled* sUnhandledHead;
extern MUnhandled* sUnhandledTail;
extern MObject* sCapInflight;

/* the cleanup queue shared with the GC-integration finalizer tier */
typedef struct MCleanup {
    MValue cb, held;
    struct MCleanup* next;
} MCleanup;
extern MCleanup *sCleanupHead, *sCleanupTail;

/* faces the staying tier exports to the promise tier */
MValue native_map_group_by(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_array_isArray(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
void fa_receiver_tag(MValue rec, char* buf, size_t bufLen);

/* the WeakRef tier faces; called by the GC-integration roots (defs
 * move with obj-mapset.c) */
void roots_weak(void);
void trace_wref(void* self);
void trace_freg(void* self);
void fin_wref(void* self);
void weakref_post_mark(void);

/* console-style inspection shared by the container tier (defs stay in
 * object.c; moved here at cut 8) */
typedef struct {
    void* seen[64];
    uint32_t nseen;
    char* buf;
    size_t len, cap;
} Inspect;
void inspect_value(struct VM* vm, Inspect* is, MValue v, int depth);
uint32_t m_string_hash(MString* s);

/* promise-tier faces; used by the staying Map/Set combinator tier and
 * the GC-integration roots (defs move with obj-promise.c) */
MValue read_prop_absorbing(struct VM* vm, MValue obj, const char* key, int* threw);
char* iter_refusal_text(struct VM* vm, MValue v);
void roots_jobs(void);

/* array-tier helpers; fromAsync/species machinery (the def stays with
 * the fromAsync tier in object.c) and the species tier (moved to
 * obj-array.c) */
uint64_t arrlike_clamp_len(double d);
int is_carrier_target(MValue v);
MValue species_ctor(struct VM* vm, MValue O, MValue defaultCtor,
                    int* threw, MValue* err);
MValue ta_species_create(struct VM* vm, MValue exemplar,
                         const MValue* argList, uint32_t argc,
                         int* threw, MValue* err);
MValue ta_same_type_create(struct VM* vm, MValue exemplar,
                           const MValue* argList, uint32_t argc,
                           int* threw, MValue* err);
MValue iter_to_object(struct VM* vm, MValue thisv, const char* who);
MValue native_array_of(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue native_object_is(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);

/* the fromAsync tier's CreateDataPropertyOrThrow (defined later with
 * the fromAsync tier; shared with File) */
int fa_define_index(struct VM* vm, MValue array, double k, MValue v,
                    MValue* err);

/* the combinator tier's iterator-close helper (defined later with
 * the combinator tier) */
void combinator_iter_close(struct VM* vm, MValue it);

/* the well-known symbol boot helper (defined later; shared) */
MValue fa_wellknown(struct VM* vm, const char* name);

/* the shared iterator mint (defined with the intrinsic iterators) */
struct MObject* iter_mint(struct VM* vm, MValue src, uint32_t protoOffset,
                          uint32_t kind);

/* symbol-protocol helpers; used by the RegExp @@matcher arms */
MValue sym_matcher(struct VM* vm, MValue matcher, const char* sym, const char* hint);
MValue scalar_to_string_arg(struct VM* vm, MValue v);

/* buffer/typed-array constructors; used by the structuredClone deep-clone */
MArrayBuffer* m_array_buffer_new(size_t byteLength);
MTypedArray* m_typedarray_new(MArrayBuffer* buf, size_t byteOffset, uint32_t length, uint8_t elemKind);
MDataView* m_dataview_new(MArrayBuffer* buf, size_t byteOffset, uint32_t byteLength);

#endif
