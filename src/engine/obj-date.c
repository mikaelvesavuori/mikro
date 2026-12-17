/* obj-date.c — the Date tier (instances, UTC-family getters, statics,
 * parser, renderer), split from object.c (the strata table);
 * the corpus byte-diff pins behavior. Shared cross-stratum helpers live
 * in object-internal.h. */
#include "object.h"
#include "object-internal.h"
#include "gc.h"
#include "codec.h"
#include "vm.h"
#include "host.h"
#include <time.h>
#include <math.h>

static double time_clip(double t);
static long date_days_from_civil(long y, unsigned m, long d);

/* — Date instances —
 * Spec dates are ordinary objects carrying the [[DateValue]] internal
 * slot. mikro: an ordinary MObject with the hidden, engine-owned key
 * "\x01timeValue" (m_number_value ms). Hidden keys never reach user
 * surfaces (they ride the \x01 convention; hex-digit trap: no hex
 * digit may follow \x01). The brand is the slot — brand checks read
 * it; instanceof Date rides the prototype chain; own props / define-
 * Property / gOPD / the JSON toJSON consult all come for free. UTC
 * only, by deviations §1 — the non-UTC getters answer the UTC
 * faces (local-zone tests diverge; documented deviation). */
static MString* date_ms_key(void) {
    static MString* k = NULL;
    if (!k) k = m_string_ascii("\x01timeValue");
    return k;
}

double date_ms_of(MObject* o) {
    MValue* s = m_object_find(o, m_ptr_value(date_ms_key()));
    return s ? m_as_double(*s) : NAN;
}

int m_is_date(MValue v) {
    if (!m_is_obj(v)) return 0;
    return m_object_find(m_as_obj(v), m_ptr_value(date_ms_key())) != NULL;
}

static MObject* require_date_obj(VM* vm, MValue thisv, const char* name) {
    if (!m_is_date(thisv))
        m_throw_named(vm, "TypeError",
                      "Method Date.prototype.%s called on incompatible "
                      "receiver", name);
    return m_as_obj(thisv);
}

static double now_ms_realtime(void) {
    /* spec: Date.now() is an integer number of milliseconds */
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0)
        return (double)ts.tv_sec * 1000.0 + (double)(ts.tv_nsec / 1000000L);
    return (double)time(NULL) * 1000.0;
}

static MValue native_date_parse(VM* vm, MValue thisv, MValue* args, uint32_t argc);

/* the wrapper-tier recipe shared by the own-property natives —
 * the string primitive held by a String wrapper, if any */
MString* string_wrapper_str(MValue thisv) {
    if (!m_is_obj(thisv)) return NULL;
    MValue* s = m_object_find(m_as_obj(thisv),
                              m_ptr_value(m_wrapper_prim_key()));
    return s && m_is_string(*s) ? m_as_string(*s) : NULL;
}
/* is k a canonical index bounded by the exotic String object? (the
 * user props a defineProperty might have minted shadow the exotic law —
 * skipped so ownKeys never double-counts) */
int str_index_bounded(MString* p, MString* k) {
    uint32_t ix;
    return m_key_to_index(m_ptr_value(k), &ix) != 0 && ix < p->len;
}

/* the thisXValue trio+symbol — node's exact TypeError shape (V8 checks
 * type only); a primitive answers itself, a wrapper answers its slot */
MValue m_this_string_value(VM* vm, MValue thisv, const char* who) {
    if (m_is_string(thisv)) return thisv;
    if (m_is_obj(thisv)) {
        MValue* s = m_object_find(m_as_obj(thisv),
                                  m_ptr_value(m_wrapper_prim_key()));
        if (s && m_is_string(*s)) return *s;
    }
    /* spec: S = ? ToString(this value) — the full spec coercion.
     * primitives coerce (numbers/booleans); objects run
     * OrdinaryToPrimitive then ToString; undefined/null/Symbol throw
     * TypeError (node's texts) */
    if (thisv == M_UNDEFINED || thisv == M_NULL)
        m_throw_named(vm, "TypeError",
            "String.prototype.%s called on null or undefined", who);
    return m_vm_to_string(vm, thisv);
}
double m_this_number_value(VM* vm, MValue thisv, const char* who) {
    if (m_is_number(thisv)) return m_as_double(thisv);
    if (m_is_obj(thisv)) {
        MValue* s = m_object_find(m_as_obj(thisv),
                                  m_ptr_value(m_wrapper_prim_key()));
        if (s && m_is_number(*s)) return m_as_double(*s);
    }
    m_throw_named(vm, "TypeError",
                  "Number.prototype.%s requires that 'this' be a Number",
                  who);
}
MValue m_this_boolean_value(VM* vm, MValue thisv, const char* who) {
    if (thisv == M_TRUE || thisv == M_FALSE) return thisv;
    if (m_is_obj(thisv)) {
        MValue* s = m_object_find(m_as_obj(thisv),
                                  m_ptr_value(m_wrapper_prim_key()));
        if (s && (*s == M_TRUE || *s == M_FALSE)) return *s;
    }
    m_throw_named(vm, "TypeError",
                  "Boolean.prototype.%s requires that 'this' be a Boolean",
                  who);
}
MValue m_this_symbol_value(VM* vm, MValue thisv, const char* who) {
    if (m_is_sym(thisv)) return thisv;
    if (m_is_obj(thisv)) {
        MValue* s = m_object_find(m_as_obj(thisv),
                                  m_ptr_value(m_wrapper_prim_key()));
        if (s && m_is_sym(*s)) return *s;
    }
    m_throw_named(vm, "TypeError",
                  "Symbol.prototype.%s requires that 'this' be a Symbol",
                  who);
}

/* the wrapper mint — under [[Construct]] the fresh carrier is
 * reused (the derived class's methods object, OrdinaryCreate-From-
 * Constructor); otherwise a fresh object chains to the kind prototype */
MValue m_mint_wrapper(VM* vm, MValue thisv, MValue prim, MObject* proto) {
    MObject* o;
    if (m_vm_native_construct(vm) && m_is_obj(thisv)) {
        o = m_as_obj(thisv);
        if (!o->proto) o->proto = proto;
    } else {
        o = m_object_new();
        o->proto = proto;
    }
    m_object_set(o, m_ptr_value(m_wrapper_prim_key()), prim);
    return m_obj_value(o);
}

MValue mint_date(VM* vm, MValue thisv, double ms) {
    MObject* o;
    if (m_vm_native_construct(vm) && m_is_obj(thisv)) {
        /* the fresh carrier OP_NEW / super() passed as thisv — the
         * derived class's methods object as proto, per OrdinaryCreate-
         * FromConstructor; reuse it (its proto is already right) */
        o = m_as_obj(thisv);
        if (!o->proto) o->proto = m_date_proto(vm);
    } else {
        o = m_object_new();
        o->proto = m_date_proto(vm);
    }
    m_object_set(o, m_ptr_value(date_ms_key()),
                 m_number_value(time_clip(ms)));
    return m_obj_value(o);
}

/* Howard Hinnant's civil_from_days — exact inverse of days_from_civil
 * (kept for the parse path). Decade-range safe for any long. */
static void date_civil_from_days(long z, long* yOut, unsigned* mOut, unsigned* dOut) {
    z += 719468;
    const long era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe/1460 + doe/36524 - doe/146096) / 365;
    long y = (long)yoe + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    *yOut = y + (m <= 2 ? 1 : 0);
    *mOut = m; *dOut = d;
}

typedef struct {
    long Y;
    unsigned Mo, D;
    int H, Mi, S, Ms;
    int Wd;   /* 0=Sunday */
} DateParts;

/* decompose an ms time value; 0 when ±Inf/NaN */
static int date_parts_from_ms(double ms, DateParts* p) {
    if (!isfinite(ms)) return 0;
    double daysD = floor(ms / 86400000.0);
    double rem = ms - daysD * 86400000.0;
    if (rem < 0) { daysD -= 1.0; rem += 86400000.0; }
    long days = (long)daysD;
    int wd = (int)((days % 7 + 7 + 4) % 7);   /* 1970-01-01 was a Thursday */
    long y;
    unsigned mo, da;
    date_civil_from_days(days, &y, &mo, &da);
    double secsD = floor(rem / 1000.0);
    double msRem = rem - secsD * 1000.0;
    long secs = (long)secsD;
    p->Y = y; p->Mo = mo; p->D = da;
    p->H = (int)(secs / 3600);
    p->Mi = (int)((secs / 60) % 60);
    p->S = (int)(secs % 60);
    p->Ms = (int)floor(msRem);
    p->Wd = wd;
    return 1;
}

/* spec MakeTime (UTC): components truncated, NaN when any is ±Inf/NaN */
static double date_make_time(double hour, double min, double sec, double ms) {
    if (!isfinite(hour) || !isfinite(min) || !isfinite(sec) || !isfinite(ms))
        return NAN;
    double t = trunc(hour) * 3600000.0 + trunc(min) * 60000.0 +
               trunc(sec) * 1000.0 + trunc(ms);
    return isfinite(t) ? t : NAN;
}

/* spec MakeDay (UTC): month is 0-based and may be any integer; the
 * year-0-99 → 1900+ shift; out-of-range ms renders invalid */
static double date_make_day(double year, double month, double date) {
    if (!isfinite(year) || !isfinite(month) || !isfinite(date)) return NAN;
    double y = trunc(year), m = trunc(month), d = trunc(date);
    /* the two-digit-year offset is the ctor/UTC-only law (spec
     * Date & Date.UTC) — it is applied at those call sites, not here:
     * the setters pass full years through make_day unchanged */
    /* normalize the 0-based month (negative/huge are legal) */
    double yAdj = floor(m / 12.0);
    double mi = m - yAdj * 12.0; /* 0..11 */
    double yF = y + yAdj;
    if (!isfinite(yF)) return NAN;
    if (yF > 275760.0 || yF < -275700.0) return NAN;
    if (d > 1e15 || d < -1e15) return NAN;
    long days = date_days_from_civil((long)yF, (unsigned)(mi + 1), (long)d);
    if (days < -100000000000L || days > 100000000000L) return NAN;
    double t = (double)days * 86400000.0;
    return (t > 8.64e15 || t < -8.64e15) ? NAN : (double)days;
}

/* spec MakeDate */
static double date_make_date(double day, double time) {
    if (!isfinite(day) || !isfinite(time)) return NAN;
    double t = day * 86400000.0 + time;
    return (t > 8.64e15 || t < -8.64e15) ? NAN : t;
}

/* argument coercion to doubles; Symbols throw (implicit coercion poison,
 * same law as every other implicit conversion) */
static double date_arg_num(VM* vm, MValue v) {
    if (m_is_sym(v))
        m_throw_named(vm, "TypeError",
                      "Cannot convert a Symbol value to a number");
    if (prim_spec_object(v))
        v = m_vm_to_primitive(vm, v, 1 /* number hint */);
    return m_to_number_value(vm, v);
}

static double now_ms_spec(void) { return now_ms_realtime(); }

static MString* date_format(double ms, int mode); /* fwd: the plain-call string */

static MValue native_date_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    /* spec Date(...) as a function: returns String(now), never a date
     * object (new.target is undefined for plain calls — mikro tracks
     * it in the VM's nativeConstruct flag) */
    if (!m_vm_native_construct(vm))
        return m_ptr_value(date_format(now_ms_spec(), 0));
    if (argc == 0)
        return mint_date(vm, thisv, now_ms_spec());
    if (argc == 1) {
        MValue a = args[0];
        /* spec: Let v be ? ToPrimitive(value). If Type(v) is String,
         * parse it; otherwise ToNumber(v). mikro's flat ToPrimitive:
         * a string is itself (ISO parse), a number coerces, objects
         * (which need the user valueOf/toString — the side-effect
         * order tier) answer NaN */
        if (m_is_string(a)) {
            MValue fake[1] = { a };
            return mint_date(vm, thisv, m_as_double(native_date_parse(vm, M_UNDEFINED,
                                                                 fake, 1)));
        }
        double t;
        if (m_is_date(a)) {
            /* spec 20.3.2.2 step 3.a: a Date argument carries its own
             * time value — thisTimeValue, never the string round-trip */
            t = date_ms_of(m_as_obj(a));
        } else if (prim_spec_object(a)) {
            /* spec 3.b: v = ? ToPrimitive(value) (hint "default");
             * its abrupt completions propagate — then a String v
             * parses as a date, otherwise ToNumber(v) */
            MValue v = m_vm_to_primitive(vm, a, 0 /* "default" */);
            if (m_is_string(v)) {
                MValue fake[1] = { v };
                t = m_as_double(native_date_parse(vm, M_UNDEFINED,
                                                  fake, 1));
            } else {
                t = date_arg_num(vm, v);
            }
        } else if (m_is_sym(a))
            m_throw_named(vm, "TypeError",
                          "Cannot convert a Symbol value to a number");
        else if (a == M_UNDEFINED) t = NAN;      /* ToNumber(undefined) = NaN (Invalid) */
        else if (a == M_NULL || a == M_TRUE || a == M_FALSE || m_is_number(a))
            t = date_arg_num(vm, a);
        else
            t = NAN;                             /* unreachable — every kind is handled */
        return mint_date(vm, thisv, t);
    }
    /* argc ≥ 2: year, month[, date[, hours[, min[, sec[, ms]]]]] — UTC.
     * the two-digit offset is a ctor law (spec: if the year is in
     * [0, 99], add 1900) — and only here (and Date.UTC) */
    double y = date_arg_num(vm, args[0]);
    {
        double yi = trunc(y); /* spec: ToInteger(year) before the range
                               * test; NaN/Infinity stay themselves */
        if (yi >= 0 && yi <= 99) y = yi + 1900;
    }
    double mo = date_arg_num(vm, args[1]);
    double da = argc > 2 ? date_arg_num(vm, args[2]) : 1;
    double h = argc > 3 ? date_arg_num(vm, args[3]) : 0;
    double mi = argc > 4 ? date_arg_num(vm, args[4]) : 0;
    double sec = argc > 5 ? date_arg_num(vm, args[5]) : 0;
    double msArg = argc > 6 ? date_arg_num(vm, args[6]) : 0;
    return mint_date(vm, thisv,
                     date_make_date(date_make_day(y, mo, da),
                                    date_make_time(h, mi, sec, msArg)));
}

static MValue native_date_get_time(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    (void)args; (void)argc;
    MObject* o = require_date_obj(vm, thisv, "getTime");
    return m_number_value(date_ms_of(o));
}

static MValue native_date_value_of(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    (void)args; (void)argc;
    MObject* o = require_date_obj(vm, thisv, "valueOf");
    return m_number_value(date_ms_of(o));
}

static MValue native_date_now(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    return m_number_value(now_ms_realtime());
}

/* spec Date.UTC(year, month[, …]) — the year rule and UTC math, no
 * instance; NaN for out-of-range, like the ctor */
static MValue native_date_UTC(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0) return m_number_value(NAN);
    double y = date_arg_num(vm, args[0]);
    {
        double yi = trunc(y); /* spec: ToInteger(year) before the range
                               * test; NaN/Infinity stay themselves */
        if (yi >= 0 && yi <= 99) y = yi + 1900;
    }
    double mo = argc > 1 ? date_arg_num(vm, args[1]) : 0;
    double da = argc > 2 ? date_arg_num(vm, args[2]) : 1;
    double h = argc > 3 ? date_arg_num(vm, args[3]) : 0;
    double mi = argc > 4 ? date_arg_num(vm, args[4]) : 0;
    double sec = argc > 5 ? date_arg_num(vm, args[5]) : 0;
    double msArg = argc > 6 ? date_arg_num(vm, args[6]) : 0;
    return m_number_value(time_clip(
        date_make_date(date_make_day(y, mo, da),
                       date_make_time(h, mi, sec, msArg))));
}

static long date_days_from_civil(long y, unsigned m, long d) {
    /* Howard Hinnant's days_from_civil — exact, timezone-free */
    y -= m <= 2;
    const long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const long doy = (153L * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const long doe = (long)yoe * 365L + yoe / 4 - yoe / 100 + doy;
    return era * 146097L + doe - 719468L;
}


/* mikro's own Date→String forms (spec: the zero-value round-trip —
 * Date.parse(d.toString()) must equal +d). The ISO path covers ISO;
 * this arm covers the "Www[,] dd Mmm yyyy hh:mm:ss GMT[+0000] [(...)]"
 * shapes mikro itself emits. Non-UTC offsets are out of the profile
 * (mikro is UTC-mode) and are refused. */
static int m_units_eq_ascii(const uint16_t* p, const char* lit) {
    size_t n = strlen(lit);
    for (size_t i = 0; i < n; i++)
        if (p[i] != (uint16_t)(unsigned char)lit[i]) return 0;
    return 1;
}
static double date_parse_rfc2822(MString* s) {
    static const char* const kWd[7] = { "Sun","Mon","Tue","Wed","Thu",
                                        "Fri","Sat" };
    static const char* const kMon[12] = { "Jan","Feb","Mar","Apr","May",
                                          "Jun","Jul","Aug","Sep","Oct",
                                          "Nov","Dec" };
    const uint16_t* p = s->units, *end = p + s->len;
    int wd = -1;
    for (int i = 0; i < 7; i++) {
        size_t wl = strlen(kWd[i]);
        if (s->len >= wl && m_units_eq_ascii(p, kWd[i]) &&
            (s->len == wl || p[wl] == ' ' || p[wl] == ',')) {
            wd = i; p += wl; break;
        }
    }
    if (wd < 0) return NAN;
    if (p < end && *p == ',') p++;
    while (p < end && *p == ' ') p++;
    /* two field orders, both mikro output:
     * toString: Mmm dd yyyy hh:mm:ss GMT+0000 (comment)
     * toUTCString: dd Mmm yyyy hh:mm:ss GMT
     * try the month-first shape, then the day-first shape */
    long d = -1, y = -1;
    int mo = -1, nd = 0;
    int tryMonthFirst = 0;
    if (end - p >= 3) {
        for (int i = 0; i < 12; i++)
            if (m_units_eq_ascii(p, kMon[i])) { mo = i + 1; tryMonthFirst = 1; break; }
    }
    if (tryMonthFirst) {
        p += 4; /* Mmm + space */
        d = 0; nd = 0;
        while (nd < 2 && p < end && *p >= '0' && *p <= '9') {
            d = d * 10 + (long)(*p - '0'); p++; nd++;
        }
        if (nd == 0 || p >= end || *p != ' ') return NAN;
        p++;
    } else {
        d = 0; nd = 0;
        while (nd < 2 && p < end && *p >= '0' && *p <= '9') {
            d = d * 10 + (long)(*p - '0'); p++; nd++;
        }
        if (nd == 0 || p >= end || *p != ' ') return NAN;
        p++;
        if (end - p < 3) return NAN;
        mo = -1;
        for (int i = 0; i < 12; i++)
            if (m_units_eq_ascii(p, kMon[i]) && p[3] == ' ') { mo = i + 1; break; }
        if (mo < 0) return NAN;
        p += 4; /* Mmm + space */
    }
    {
        int neg = 0;
        if (p < end && *p == '-') { neg = 1; p++; }
        y = 0; nd = 0;
        while (p < end && *p >= '0' && *p <= '9' && nd < 6) {
            y = y * 10 + (long)(*p - '0'); p++; nd++;
        }
        if (nd == 0 || p >= end || *p != ' ') return NAN;
        p++;
        if (neg) y = -y;
    }
    long hv = 0, mv = 0, sv = 0;
    for (int k = 0; k < 3; k++) {
        if (end - p < 2 || p[0] < '0' || p[0] > '9' ||
            p[1] < '0' || p[1] > '9') return NAN;
        long v = (long)(p[0] - '0') * 10 + (long)(p[1] - '0');
        p += 2;
        if (k < 2) { if (p >= end || *p != ':') return NAN; p++; }
        if (k == 0) hv = v; else if (k == 1) mv = v; else sv = v;
    }
    while (p < end && *p == ' ') p++;
    if (end - p < 3 || !m_units_eq_ascii(p, "GMT")) return NAN;
    p += 3;
    if (p < end && (*p == '+' || *p == '-')) {
        int sg = *p == '-';
        (void)sg;
        p++;
        if (end - p < 4 || p[0] != '0' || p[1] != '0' ||
            p[2] != '0' || p[3] != '0') return NAN;
        p += 4;
    } else if (p < end && *p != ' ') {
        return NAN;
    }
    if (p < end) {
        /* an optional parenthesized comment (" (Coordinated Universal Time)") */
        if (*p == ' ') { while (p < end && *p == ' ') p++; }
        if (p < end && *p == '(') {
            int depth = 1; p++;
            while (p < end && depth) {
                if (*p == '(') depth++;
                else if (*p == ')') depth--;
                p++;
            }
            if (depth) return NAN;
        }
    }
    if (p != end) return NAN;
    double days = (double)date_days_from_civil(y, (unsigned)mo, d);
    double t = days * 86400000.0 +
               ((double)hv * 3600.0 + (double)mv * 60.0 + (double)sv) * 1000.0;
    return time_clip(t);
}

static MValue native_date_parse(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    (void)vm; (void)thisv;
    if (argc < 1 || !m_is_string(args[0]))
        return m_number_value((double)NAN);
    MString* s = m_as_string(args[0]);
    { /* the RFC shape mikro itself emits (spec round-trip law) */
        double rfc = date_parse_rfc2822(s);
        if (!isnan(rfc)) return m_number_value(rfc);
    }
    const uint16_t* p = s->units;
    const uint16_t* end = p + s->len;
    int nd;
    long vals[7]; /* y, mo, d, h, mi, sec, (zone folded in) */
    long* out = vals;
#define DP_DIGITS(n) \
    do {                                                                 \
        nd = 0;                                                          \
        long acc = 0;                                                    \
        while (nd < (n) && p + nd < end &&                               \
               p[nd] >= (uint16_t)'0' && p[nd] <= (uint16_t)'9') {       \
            acc = acc * 10 + (long)(p[nd] - (uint16_t)'0');              \
            nd++;                                                        \
        }                                                               \
        p += nd;                                                        \
        *out++ = acc; \
        if (nd != (n)) return m_number_value((double)NAN);               \
    } while (0)
#define DP_NAN() return m_number_value((double)NAN)

    /* the ISO year: exactly four digits, or the extended form — sign
     * plus exactly six digits (spec sec-date-time-string; the
     * negative-year family — node parses "-000001-07-01T00:00Z") */
    int yearSigned = 0, yearNeg = 0;
    if (p < end && (*p == (uint16_t)'-' || *p == (uint16_t)'+')) {
        yearSigned = 1;
        yearNeg = *p == (uint16_t)'-';
        p++;
        DP_DIGITS(6);
    } else {
        DP_DIGITS(4); /* V8's "202" / two-digit legacy years are its
                         own loose family — out-of-profile NaN */
    }
    if (yearSigned && yearNeg) {
        if (vals[0] == 0) DP_NAN(); /* extended year minus zero: rejected */
        vals[0] = -vals[0];
    }
    vals[2] = 1; /* day defaults to 1 for the bare-year / YYYY-MM forms */
    if (p < end) {
        if (*p != (uint16_t)'-') DP_NAN();
        p++;
        DP_DIGITS(2); /* month */
        if (p < end) {
            if (*p != (uint16_t)'-') DP_NAN();
            p++;
            DP_DIGITS(2); /* day */
        }
    } else {
        vals[1] = 1; /* bare year: YYYY = YYYY-01-01 (ECMA form) */
    }
    vals[3] = vals[4] = vals[5] = 0; /* h mi sec */
    out = &vals[3];
    double msFrac = 0;
    if (p < end && (*p == (uint16_t)'T' || *p == (uint16_t)' ')) {
        p++;
        DP_DIGITS(2); /* hour */
        if (p >= end || *p != (uint16_t)':') DP_NAN();
        p++;
        DP_DIGITS(2); /* minute */
        if (p < end && *p == (uint16_t)':') {
            p++;
            DP_DIGITS(2); /* second */
        }
        if (p < end && *p == (uint16_t)'.') {
            p++;
            nd = 0;
            long acc = 0;
            while (p < end && *p >= (uint16_t)'0' && *p <= (uint16_t)'9' &&
                   nd < 9) {
                if (nd < 3) acc = acc * 10 + (*p - (uint16_t)'0');
                p++; nd++;
            }
            if (nd == 0) DP_NAN();
            while (nd < 3) { acc *= 10; nd++; }
            msFrac = (double)(acc % 1000);
        }
    }
    /* zone: 'Z' | (+|-)HH[:]MM | absent (= UTC, the profile's law) */
    long zoneMin = 0;
    if (p < end && (*p == (uint16_t)'Z' || *p == (uint16_t)'z')) {
        p++;
    } else if (p < end && (*p == (uint16_t)'+' || *p == (uint16_t)'-')) {
        int neg = *p == (uint16_t)'-';
        p++;
        if (end - p < 2 || p[0] < (uint16_t)'0' || p[0] > (uint16_t)'9' ||
            p[1] < (uint16_t)'0' || p[1] > (uint16_t)'9')
            DP_NAN();
        long zh = ((long)(p[0] - (uint16_t)'0')) * 10 + (p[1] - (uint16_t)'0');
        p += 2;
        long zm = 0;
        if (p < end && *p == (uint16_t)':') p++;
        if (end - p >= 2 && p[0] >= (uint16_t)'0' && p[0] <= (uint16_t)'9' &&
            p[1] >= (uint16_t)'0' && p[1] <= (uint16_t)'9') {
            zm = ((long)(p[0] - (uint16_t)'0')) * 10 + (p[1] - (uint16_t)'0');
            p += 2;
        }
        zoneMin = neg ? -1L * (zh * 60 + zm) : (zh * 60 + zm);
    }
    if (p != end) DP_NAN();
    if (vals[1] < 1 || vals[1] > 12 || vals[2] < 1 || vals[2] > 31 ||
        vals[3] > 23 || vals[4] > 59 || vals[5] > 59)
        DP_NAN();
    long days = date_days_from_civil(vals[0], (unsigned)vals[1], (unsigned)vals[2]);
    long secs = days * 86400L + vals[3] * 3600 + vals[4] * 60 + vals[5]
              - zoneMin * 60L;
    return m_number_value(time_clip((double)secs * 1000.0 + msFrac));
#undef DP_DIGITS
#undef DP_NAN
}



/* — the UTC-family getters (the non-UTC faces answer the same
 * values — deviations §1) — */
static double require_date_ms(VM* vm, MValue thisv, const char* name) {
    MObject* o = require_date_obj(vm, thisv, name);
    return date_ms_of(o);
}

#define DATE_GETTER(jsname, field) \
    static MValue native_date_##jsname(VM* vm, MValue thisv,               \
                                       MValue* args, uint32_t argc) {      \
        (void)args; (void)argc;                                            \
        double ms = require_date_ms(vm, thisv, #jsname);                   \
        DateParts p;                                                       \
        if (!date_parts_from_ms(ms, &p)) return m_number_value(NAN);       \
        switch (field) {                                                   \
            case 0: return m_number_value((double)p.Y);                    \
            case 1: return m_number_value((double)p.Mo - 1); /* 0-based */ \
            case 2: return m_number_value((double)p.D);                    \
            case 3: return m_number_value((double)p.Wd);                   \
            case 4: return m_number_value((double)p.H);                    \
            case 5: return m_number_value((double)p.Mi);                   \
            case 6: return m_number_value((double)p.S);                    \
            case 7: return m_number_value((double)p.Ms);                   \
        }                                                                  \
        return m_number_value(NAN);                                        \
    }

DATE_GETTER(getFullYear, 0)
DATE_GETTER(getMonth, 1)
DATE_GETTER(getDate, 2)
DATE_GETTER(getDay, 3)
DATE_GETTER(getHours, 4)
DATE_GETTER(getMinutes, 5)
DATE_GETTER(getSeconds, 6)
DATE_GETTER(getMilliseconds, 7)
DATE_GETTER(getUTCFullYear, 0)
DATE_GETTER(getUTCMonth, 1)
DATE_GETTER(getUTCDate, 2)
DATE_GETTER(getUTCDay, 3)
DATE_GETTER(getUTCHours, 4)
DATE_GETTER(getUTCMinutes, 5)
DATE_GETTER(getUTCSeconds, 6)
DATE_GETTER(getUTCMilliseconds, 7)
#undef DATE_GETTER

/* spec getTimezoneOffset: minutes between UTC and local — UTC-only
 * profile answers 0 */

/* spec TimeClip: |t| > 8.64e15 or non-finite → the Invalid Date (NaN) */
static double time_clip(double t) {
    if (!isfinite(t)) return NAN;
    double a = fabs(trunc(t));
    if (a > 8.64e15) return NAN;
    return trunc(t) + 0.0; /* -0 → +0 */
}

static void date_set_ms(MObject* o, double ms) {
    MValue* s = m_object_find(o, m_ptr_value(date_ms_key()));
    if (s) *s = m_number_value(time_clip(ms));
}

/* read current components; NaN time → all-NaN components (spec: NaN
 * parts propagate; explicit arg components override them) */
typedef struct {
    double Y, Mo, D, H, Mi, S, Ms;
} DateArgsParts;
static void date_parts_from_ms_args(double t, DateArgsParts* p) {
    DateParts q;
    if (date_parts_from_ms(t, &q)) {
        p->Y = (double)q.Y; p->Mo = (double)q.Mo - 1; p->D = (double)q.D;
        p->H = (double)q.H; p->Mi = (double)q.Mi; p->S = (double)q.S;
        p->Ms = (double)q.Ms;
    } else {
        p->Y = p->Mo = p->D = p->H = p->Mi = p->S = p->Ms = NAN;
    }
}

static MValue date_setter_self(MObject* o, double t, const char* retname) {
    (void)retname;
    date_set_ms(o, t);
    return m_number_value(time_clip(t));
}

/* spec setTime: the only setter with no component math */
static MValue native_date_setTime(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MObject* o = require_date_obj(vm, thisv, "setTime");
    /* the single argument is required: absent === undefined → NaN
     * (TimeClip(undefined) → Invalid; spec Date.prototype.setTime) */
    double t = date_arg_num(vm, argc > 0 ? args[0] : M_UNDEFINED);
    return date_setter_self(o, t, "setTime");
}

/* the component setters: (a, b, c, …) — unspecified args keep the
 * current component. Brand check precedes ToNumber of args (spec). */
/* spec order: the [[DateValue]] is read first (before arg coercion);
 * then the present args are ToNumber'd left-to-right (ToPrimitive on
 * objects — valueOf fires exactly once each, its throw propagates);
 * then the NaN law branches: setFullYear/setUTCFullYear treat an
 * invalid receiver as +0 (the spec's reset law); every other setter
 * returns NaN without writing the slot (pending valueOf mutations
 * to the receiver stay visible). */
#define DATE_SETTER(jsname, FieldFn, NANRESET) \
    static MValue native_date_##jsname(VM* vm, MValue thisv,              \
                                       MValue* args, uint32_t argc) {     \
        MObject* o = require_date_obj(vm, thisv, #jsname);                \
        double tv = date_ms_of(o);                                        \
        if (isnan(tv) && !(NANRESET)) {                                   \
            for (uint32_t i = 0; i < argc; i++)                           \
                (void)date_arg_num(vm, args[i]);                          \
            return m_number_value(NAN);                                   \
        }                                                                 \
        if (isnan(tv)) tv = 0; /* setFullYear/setUTCFullYear: t = +0 */   \
        DateArgsParts p;                                                  \
        date_parts_from_ms_args(tv, &p);                                  \
        FieldFn(vm, &p, args, argc);                                      \
        double t = date_make_date(date_make_day(p.Y, p.Mo, p.D),          \
                                  date_make_time(p.H, p.Mi, p.S, p.Ms));  \
        return date_setter_self(o, t, #jsname);                           \
    }

#define DATE_SET_FULLYEAR(vm, p, args, argc) \
    do {                                                                 \
        (p)->Y = date_arg_num(vm, argc > 0 ? args[0] : M_UNDEFINED);                  \
        if (argc > 1) (p)->Mo = date_arg_num(vm, args[1]);                 \
        if (argc > 2) (p)->D = date_arg_num(vm, args[2]);                  \
    } while (0)
#define DATE_SET_MONTH(vm, p, args, argc) \
    do {                                                                 \
        (p)->Mo = date_arg_num(vm, argc > 0 ? args[0] : M_UNDEFINED);                 \
        if (argc > 1) (p)->D = date_arg_num(vm, args[1]);                  \
    } while (0)
#define DATE_SET_DATE(vm, p, args, argc) \
    do {                                                                 \
        (p)->D = date_arg_num(vm, argc > 0 ? args[0] : M_UNDEFINED);                  \
    } while (0)
#define DATE_SET_HOURS(vm, p, args, argc) \
    do {                                                                 \
        (p)->H = date_arg_num(vm, argc > 0 ? args[0] : M_UNDEFINED);                  \
        if (argc > 1) (p)->Mi = date_arg_num(vm, args[1]);                 \
        if (argc > 2) (p)->S = date_arg_num(vm, args[2]);                  \
        if (argc > 3) (p)->Ms = date_arg_num(vm, args[3]);                 \
    } while (0)
#define DATE_SET_SECONDS(vm, p, args, argc) \
    do {                                                                 \
        (p)->S = date_arg_num(vm, argc > 0 ? args[0] : M_UNDEFINED);                  \
        if (argc > 1) (p)->Ms = date_arg_num(vm, args[1]);                 \
    } while (0)
#define DATE_SET_MILLISECONDS(vm, p, args, argc) \
    do {                                                                 \
        (p)->Ms = date_arg_num(vm, argc > 0 ? args[0] : M_UNDEFINED);                 \
    } while (0)

DATE_SETTER(setFullYear, DATE_SET_FULLYEAR, 1)
DATE_SETTER(setUTCFullYear, DATE_SET_FULLYEAR, 1)
DATE_SETTER(setMonth, DATE_SET_MONTH, 0)
DATE_SETTER(setUTCMonth, DATE_SET_MONTH, 0)
DATE_SETTER(setDate, DATE_SET_DATE, 0)
DATE_SETTER(setUTCDate, DATE_SET_DATE, 0)
DATE_SETTER(setHours, DATE_SET_HOURS, 0)
DATE_SETTER(setUTCHours, DATE_SET_HOURS, 0)
DATE_SETTER(setSeconds, DATE_SET_SECONDS, 0)
DATE_SETTER(setUTCSeconds, DATE_SET_SECONDS, 0)
DATE_SETTER(setMilliseconds, DATE_SET_MILLISECONDS, 0)
DATE_SETTER(setUTCMilliseconds, DATE_SET_MILLISECONDS, 0)

/* setMinutes is its own shape (h/min/sec/ms ordering with a count-1
 * quirk handled by the variadic spec — write it out plainly) */
static MValue native_date_setMinutes(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MObject* o = require_date_obj(vm, thisv, "setMinutes");
    double tv = date_ms_of(o);
    if (isnan(tv)) { /* the spec's NaN-read law: coerce args, return NaN, no slot write */
        for (uint32_t i = 0; i < argc; i++)
            (void)date_arg_num(vm, args[i]);
        return m_number_value(NAN);
    }
    DateArgsParts p;
    date_parts_from_ms_args(tv, &p);
    p.Mi = date_arg_num(vm, argc > 0 ? args[0] : M_UNDEFINED);
    if (argc > 1) p.S = date_arg_num(vm, args[1]);
    if (argc > 2) p.Ms = date_arg_num(vm, args[2]);
    double t = date_make_date(date_make_day(p.Y, p.Mo, p.D),
                              date_make_time(p.H, p.Mi, p.S, p.Ms));
    return date_setter_self(o, t, "setMinutes");
}
static MValue native_date_setUTCMinutes(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MObject* o = require_date_obj(vm, thisv, "setUTCMinutes");
    double tv = date_ms_of(o);
    if (isnan(tv)) { /* the spec's NaN-read law: coerce args, return NaN, no slot write */
        for (uint32_t i = 0; i < argc; i++)
            (void)date_arg_num(vm, args[i]);
        return m_number_value(NAN);
    }
    DateArgsParts p;
    date_parts_from_ms_args(tv, &p);
    p.Mi = date_arg_num(vm, argc > 0 ? args[0] : M_UNDEFINED);
    if (argc > 1) p.S = date_arg_num(vm, args[1]);
    if (argc > 2) p.Ms = date_arg_num(vm, args[2]);
    double t = date_make_date(date_make_day(p.Y, p.Mo, p.D),
                              date_make_time(p.H, p.Mi, p.S, p.Ms));
    return date_setter_self(o, t, "setUTCMinutes");
}
#undef DATE_SETTER

static MValue native_date_get_timezone_offset(VM* vm, MValue thisv,
                                              MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    double ms = require_date_ms(vm, thisv, "getTimezoneOffset");
    return m_number_value(isnan(ms) ? NAN : 0); /* UTC-mode */
}

static const char* kWDayShort[7] = { "Sun", "Mon", "Tue", "Wed",
                                     "Thu", "Fri", "Sat" };
static const char* kMonShort[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                     "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };

/* year rendering: |y| <= 9999 → zero-padded 4 (sign kept when negative);
 * wider years print plain. ISO (mode 4) uses the spec's 6-digit floor
 * for negative years. */
static void date_year_buf(long y, char* out, size_t cap, int iso) {
    if (iso) {
        if (y < 0) snprintf(out, cap, "-%06ld", -y);
        else if (y <= 9999) snprintf(out, cap, "%04ld", y);
        else if (y <= 999999) snprintf(out, cap, "+%06ld", y);
        else snprintf(out, cap, "+%ld", y);
        return;
    }
    if (y < 0) {
        long ay = -y;
        if (ay <= 9999) snprintf(out, cap, "-%04ld", ay);
        else snprintf(out, cap, "-%ld", ay);
    }
    else if (y <= 9999) snprintf(out, cap, "%04ld", y);
    else snprintf(out, cap, "%ld", y);
}

static MString* date_format(double ms, int mode) {
    /* mode 0 full toString, 1 date-only, 2 time-only, 3 toUTCString,
     * 4 ISO 8601 */
    DateParts p;
    if (!date_parts_from_ms(ms, &p)) {
        if (mode == 4) return NULL;   /* toISOString throws; toJSON null */
        return m_string_ascii("Invalid Date");
    }
    char ybuf[32], buf[128]; /* sizes cover GCC's worst-case %ld (sign + 19 digits) */
    date_year_buf(p.Y, ybuf, sizeof ybuf, mode == 4);
    switch (mode) {
    case 0:
        snprintf(buf, sizeof buf,
                 "%s %s %02u %s %02d:%02d:%02d GMT+0000 (Coordinated Universal Time)",
                 kWDayShort[p.Wd], kMonShort[p.Mo - 1], p.D, ybuf,
                 p.H, p.Mi, p.S);
        break;
    case 1:
        snprintf(buf, sizeof buf, "%s %s %02u %s",
                 kWDayShort[p.Wd], kMonShort[p.Mo - 1], p.D, ybuf);
        break;
    case 2:
        snprintf(buf, sizeof buf,
                 "%02d:%02d:%02d GMT+0000 (Coordinated Universal Time)",
                 p.H, p.Mi, p.S);
        break;
    case 3:
        snprintf(buf, sizeof buf,
                 "%s, %02u %s %s %02d:%02d:%02d GMT",
                 kWDayShort[p.Wd], p.D, kMonShort[p.Mo - 1], ybuf,
                 p.H, p.Mi, p.S);
        break;
    case 4:
        snprintf(buf, sizeof buf, "%s-%02u-%02uT%02d:%02d:%02d.%03dZ",
                 ybuf, p.Mo, p.D, p.H, p.Mi, p.S, p.Ms);
        break;
    default:
        return m_string_ascii("Invalid Date");
    }
    return m_string_new(buf, (uint32_t)strlen(buf));
}

static MValue date_str_native(VM* vm, MValue thisv, const char* name, int mode) {
    double ms = require_date_ms(vm, thisv, name);   /* brand check */
    return m_ptr_value(date_format(ms, mode));
}

static MValue native_date_to_string(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    return date_str_native(vm, thisv, "toString", 0);
}
static MValue native_date_to_date_string(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    return date_str_native(vm, thisv, "toDateString", 1);
}
static MValue native_date_to_time_string(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    return date_str_native(vm, thisv, "toTimeString", 2);
}
static MValue native_date_to_locale_string(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    return date_str_native(vm, thisv, "toLocaleString", 0);
}
static MValue native_date_to_locale_date_string(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    return date_str_native(vm, thisv, "toLocaleDateString", 1);
}
static MValue native_date_to_locale_time_string(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    return date_str_native(vm, thisv, "toLocaleTimeString", 2);
}

static MValue native_date_toUTCString(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    return date_str_native(vm, thisv, "toUTCString", 3);
}

/* spec 20.3.4.45 Date.prototype [ @@toPrimitive ] (hint ): this must
 * be an Object (functions included); the hint is compared raw against
 * "string"/"default"/"number" — no coercion of the hint itself (a
 * String object or an object whose toString returns "number" is not
 * the hint); the OrdinaryToPrimitive folder does the rest. */
static MValue native_date_to_primitive(VM* vm, MValue thisv,
                                       MValue* args, uint32_t argc) {
    if (!prim_spec_object(thisv))
        m_throw_named(vm, "TypeError",
                      "Date.prototype [ @@toPrimitive ] called on non-object");
    MValue hint = argc >= 1 ? args[0] : M_UNDEFINED;
    int isStr;
    if (m_is_string(hint)) {
        MString* hs = m_as_string(hint);
        if (m_string_eq_ascii(hs, "string") ||
            m_string_eq_ascii(hs, "default")) isStr = 1;
        else if (m_string_eq_ascii(hs, "number")) isStr = 0;
        else
            m_throw_named(vm, "TypeError", "Invalid Date @@toPrimitive hint");
    } else {
        m_throw_named(vm, "TypeError", "Invalid Date @@toPrimitive hint");
    }
    return ordinary_to_primitive(vm, thisv, isStr);
}

static MString* date_iso_string(VM* vm, MValue thisv) {
    MObject* o = require_date_obj(vm, thisv, "toISOString");
    double ms = date_ms_of(o);
    MString* s = date_format(ms, 4);
    if (!s)
        m_throw_named(vm, "RangeError", "Invalid time value");
    return s;
}

static MValue native_date_toISOString(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    return m_ptr_value(date_iso_string(vm, thisv));
}

/* Date.prototype.toJSON — spec 20.3.4.44: tv = ? ToPrimitive(O,
 * hint Number); tv a non-finite Number → null; otherwise
 * toISO = ? GetV(O, "toISOString"); IsCallable false → TypeError;
 * Call(toISO, O) — abruptions and its result propagate raw. No
 * [[DateValue]] requirement on the receiver. */
static MValue native_date_to_json(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    /* ToPrimitive on a primitive receiver is the identity; a nullish
     * receiver throws per ToObject downstream — mikro's Get handles
     * the boxes, so gate the nullish shapes explicitly */
    if (thisv == M_UNDEFINED || thisv == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot read properties of %s (reading 'toISOString')",
                      thisv == M_UNDEFINED ? "undefined" : "null");
    MValue tv = prim_spec_object(thisv)
                    ? m_vm_to_primitive(vm, thisv, 1 /* number hint */)
                    : thisv;
    if (m_is_number(tv) && !isfinite(m_as_double(tv))) return M_NULL;
    MValue toISO = get_prop_key(vm, thisv,
                                m_ptr_value(m_string_ascii("toISOString")));
    if (!m_is_fn(toISO))
        m_throw_named(vm, "TypeError", "toISOString is not a function");
    return m_call_value(vm, toISO, thisv, NULL, 0);
}

static const MNativeEntry kDateCtorNatives[] = {
    {"Date", native_date_ctor},
};

static const MNativeEntry kDateStatics[] = {
    {"now", native_date_now},
    {"parse", native_date_parse},
    {"UTC", native_date_UTC},
};

static const MNativeEntry kDateMethodNatives[] = {
    {"@@toPrimitive", native_date_to_primitive},
    {"toISOString", native_date_toISOString},
    {"getTime", native_date_get_time},
    {"toUTCString", native_date_toUTCString},
    {"toJSON", native_date_to_json},
    {"toString", native_date_to_string},
    {"toDateString", native_date_to_date_string},
    {"toTimeString", native_date_to_time_string},
    {"toLocaleString", native_date_to_locale_string},
    {"toLocaleDateString", native_date_to_locale_date_string},
    {"toLocaleTimeString", native_date_to_locale_time_string},
    {"valueOf", native_date_value_of},
    {"getFullYear", native_date_getFullYear},
    {"getMonth", native_date_getMonth},
    {"getDate", native_date_getDate},
    {"getDay", native_date_getDay},
    {"getHours", native_date_getHours},
    {"getMinutes", native_date_getMinutes},
    {"getSeconds", native_date_getSeconds},
    {"getMilliseconds", native_date_getMilliseconds},
    {"getUTCFullYear", native_date_getUTCFullYear},
    {"getUTCMonth", native_date_getUTCMonth},
    {"getUTCDate", native_date_getUTCDate},
    {"getUTCDay", native_date_getUTCDay},
    {"getUTCHours", native_date_getUTCHours},
    {"getUTCMinutes", native_date_getUTCMinutes},
    {"getUTCSeconds", native_date_getUTCSeconds},
    {"getUTCMilliseconds", native_date_getUTCMilliseconds},
    {"getTimezoneOffset", native_date_get_timezone_offset},
    {"setTime", native_date_setTime},
    {"setFullYear", native_date_setFullYear},
    {"setUTCFullYear", native_date_setUTCFullYear},
    {"setMonth", native_date_setMonth},
    {"setUTCMonth", native_date_setUTCMonth},
    {"setDate", native_date_setDate},
    {"setUTCDate", native_date_setUTCDate},
    {"setHours", native_date_setHours},
    {"setUTCHours", native_date_setUTCHours},
    {"setMinutes", native_date_setMinutes},
    {"setUTCMinutes", native_date_setUTCMinutes},
    {"setSeconds", native_date_setSeconds},
    {"setUTCSeconds", native_date_setUTCSeconds},
    {"setMilliseconds", native_date_setMilliseconds},
    {"setUTCMilliseconds", native_date_setUTCMilliseconds},
};

const MNativeEntry* m_date_ctor(uint32_t* count) {
    *count = sizeof kDateCtorNatives / sizeof kDateCtorNatives[0];
    return kDateCtorNatives;
}

const MNativeEntry* m_date_statics(uint32_t* count) {
    *count = sizeof kDateStatics / sizeof kDateStatics[0];
    return kDateStatics;
}

const MNativeEntry* m_date_methods(uint32_t* count) {
    *count = sizeof kDateMethodNatives / sizeof kDateMethodNatives[0];
    return kDateMethodNatives;
}

