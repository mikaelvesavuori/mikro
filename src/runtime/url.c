/*
 * Implementation of the url.h contract — see the header for the measured
 * surface and the documented subset.
 */
/* strict -std=c11 hides getloadavg/sysctlbyname (same class of issue as
 * the d_type workaround in modules.c) — enable the platform sources */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#else
#define _DEFAULT_SOURCE 1
#endif

#include "url.h"
#include "object.h"
#include "vm.h"
#include "value.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>
#include <pwd.h>
#include <sys/utsname.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#include <mach/mach.h>
#include <mach/processor_info.h>
#include <mach/machine.h>
#include <net/if_dl.h>
#endif

/* UrlParts lives in url.h (fetch needs it) */

typedef struct { MString* k; MString* v; } Pair;

#define URL_MAX_INPUT 8192
#define URL_MAX_PAIRS 1024

static int lower_eq(const char* a, const char* b) { return strcmp(a, b) == 0; }

static int is_special_scheme(const char* s) {
    return lower_eq(s, "http") || lower_eq(s, "https") || lower_eq(s, "ws") ||
           lower_eq(s, "wss") || lower_eq(s, "ftp") || lower_eq(s, "file");
}

static int hex_val(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* x-www-form-urlencoded serializer: [A-Za-z0-9*-._] pass through,
 * space as '+', everything else %XX (uppercase) */
static char* form_encode(const char* bytes, size_t len) {
    char* out = malloc(len * 3 + 1);
    if (!out) m_fatal("out of memory");
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = (uint8_t)bytes[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '*' || c == '-' || c == '.' || c == '_') {
            out[o++] = (char)c;
        } else if (c == ' ') {
            out[o++] = '+';
        } else {
            o += (size_t)snprintf(out + o, 4, "%%%02X", c);
        }
    }
    out[o] = '\0';
    return out;
}

/* percent-encode for pathToFileURL: everything except [A-Za-z0-9-_.~/] */
static char* path_encode(const char* in, size_t len) {
    char* out = malloc(len * 3 + 1);
    if (!out) m_fatal("out of memory");
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = (uint8_t)in[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
            c == '~' || c == '/') {
            out[o++] = (char)c;
        } else {
            o += (size_t)snprintf(out + o, 4, "%%%02X", c);
        }
    }
    out[o] = '\0';
    return out;
}

/* percent-decode bytes in [i,end) of src; invalid % sequences pass through
 * literally (WHATWG). Writes into out (cap bytes); returns length. */
static size_t pct_decode(const char* src, size_t i, size_t end, char* out, size_t cap) {
    size_t o = 0;
    while (i < end && o + 1 < cap) {
        if (src[i] == '%' && i + 2 < end) {
            int hi = hex_val((unsigned char)src[i + 1]);
            int lo = hex_val((unsigned char)src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out[o++] = (char)((hi << 4) | lo);
                i += 3;
                continue;
            }
        }
        out[o++] = src[i];
        i++;
    }
    out[o] = '\0';
    return o;
}

/* WHATWG query/fragment percent-encode: bytes outside the URL-safe set
 * (C0 controls, space, specials, non-ASCII) become %XX — non-ASCII rides
 * the string's wire form first, so UTF-8 bytes encode per triple */
static char* qf_encode(const char* in, size_t len, int isFrag, int isSpecial) {
    char* out = malloc(len * 3 + 1);
    if (!out) m_fatal("out of memory");
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = (uint8_t)in[i];
        if (c <= 0x20 || c >= 0x7F || c == '"' || c == '<' || c == '>' ||
            c == '#' || (!isFrag && isSpecial && c == 39) || (isFrag && c == '`')) {
            o += (size_t)snprintf(out + o, 4, "%%%02X", c);
        } else {
            out[o++] = (char)c;
        }
    }
    out[o] = '\0';
    return out;
}

/* WHATWG input sanitization: ASCII TAB/LF/CR are removed everywhere;
 * leading and trailing C0 controls (incl. space) are trimmed. Node does
 * exactly this — "http://h/x\r\ny" parses to "/xy" — and mikro must
 * too, or those bytes ride into fetch request lines (request smuggling) */
static size_t sanitize_url_input(const char* in, size_t len, char* out) {
    size_t start = 0, end = len;
    while (start < end && (unsigned char)in[start] <= 0x20) start++;
    while (end > start && (unsigned char)in[end - 1] <= 0x20) end--;
    size_t w = 0;
    for (size_t i = start; i < end; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == 0x09 || c == 0x0A || c == 0x0D) continue;
        out[w++] = (char)c;
    }
    out[w] = '\0';
    return w;
}

/* shared percent-encoder: encodes C0/space, DEL and non-ASCII always;
 * anything in `set` additionally */
static char* pct_ws(const char* in, size_t len, const char* set) {
    char* out = malloc(len * 3 + 1);
    if (!out) m_fatal("out of memory");
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = (uint8_t)in[i];
        if (c <= 0x20 || c >= 0x7F || (set && strchr(set, (char)c)))
            o += (size_t)snprintf(out + o, 4, "%%%02X", c);
        else out[o++] = (char)c;
    }
    out[o] = '\0';
    return out;
}

/* WHATWG path percent-encode (all real paths): C0/space, DEL/non-ASCII,
 * ", #, <, >, ?, backtick, {, }. Apostrophe stays raw; percent passes
 * through (valid escapes kept, bare % stays as-is per WHATWG). Applied
 * at parse time so fetch, dot-segment normalization and href all see
 * the same form */
static char* ws_path_encode(const char* in, size_t len) {
    return pct_ws(in, len, "\"#<>?`{}");
}

/* WHATWG userinfo percent-encode set: " # $ % & ' ( ) + , / : ; < = > ?
 * @ [ \ ] ^ ` { | } */
static char* userinfo_encode(const char* in, size_t len) {
    /* '%' is the escape char — it passes through (node keeps %40) */
    return pct_ws(in, len, "\"#$&'()+,/:;<=>?@[" "\\" "]^`{|}");
}

/* opaque path (cannot-be-a-base): only C0 controls and DEL/non-ASCII encode */
static char* opaque_encode(const char* in, size_t len) {
    char* out = malloc(len * 3 + 1);
    if (!out) m_fatal("out of memory");
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = (uint8_t)in[i];
        if (c < 0x20 || c >= 0x7F) o += (size_t)snprintf(out + o, 4, "%%%02X", c);
        else out[o++] = (char)c;
    }
    out[o] = '\0';
    return out;
}

/* user:pass split at the FIRST ':' — username encodes with the userinfo
 * set, password keeps ':' raw (WHATWG); join back with ':' */
static char* userinfo_build(const char* in, size_t len) {
    size_t colon = (size_t)-1;
    for (size_t k = 0; k < len; k++) if (in[k] == ':') { colon = k; break; }
    if (colon == (size_t)-1) return userinfo_encode(in, len);
    char* u = userinfo_encode(in, colon);
    char* pw = userinfo_encode(in + colon + 1, len - colon - 1);
    size_t ul = strlen(u) + 1 + strlen(pw);
    char* out = malloc(ul + 1);
    if (!out) m_fatal("out of memory");
    snprintf(out, ul + 1, "%s:%s", u, pw);
    free(u); free(pw);
    return out;
}

/* a path segment is exactly "." when it decodes to "." — WHATWG treats
 * %2e in any case-combination as a dot (the traversal law) */
static int is_dot_seg(const char* s) {
    char dec[16];
    size_t o = 0;
    for (const char* p2 = s; *p2 && o < sizeof dec - 1;) {
        if (p2[0] == '%' && p2[1] && p2[2]) {
            int hi = hex_val((unsigned char)p2[1]), lo = hex_val((unsigned char)p2[2]);
            if (hi >= 0 && lo >= 0) {
                dec[o++] = (char)((hi << 4) | lo);
                p2 += 3;
                continue;
            }
        }
        dec[o++] = *p2++;
    }
    dec[o] = '\0';
    dec[0] = (char)(dec[0] >= 'A' && dec[0] <= 'Z' ? dec[0] + 32 : dec[0]);
    dec[1] = dec[1] ? (char)(dec[1] >= 'A' && dec[1] <= 'Z' ? dec[1] + 32 : dec[1]) : 0;
    return (dec[0] == '.' && dec[1] == '\0');
}

static int is_dotdot_seg(const char* s) {
    char dec[16];
    size_t o = 0;
    for (const char* p2 = s; *p2 && o < sizeof dec - 1;) {
        if (p2[0] == '%' && p2[1] && p2[2]) {
            int hi = hex_val((unsigned char)p2[1]), lo = hex_val((unsigned char)p2[2]);
            if (hi >= 0 && lo >= 0) {
                dec[o++] = (char)((hi << 4) | lo);
                p2 += 3;
                continue;
            }
        }
        dec[o++] = *p2++;
    }
    dec[o] = '\0';
    for (size_t k = 0; k < o; k++) dec[k] = (char)(dec[k] >= 'A' && dec[k] <= 'Z' ? dec[k] + 32 : dec[k]);
    return strcmp(dec, "..") == 0;
}

/* parse a query string into pairs. Accepts an optional leading '?'.
 * '+' decodes to space; malformed % sequences pass through (WHATWG).
 * Pair strings are MString values (VM-owned). */
static uint32_t parse_query(VM* vm, const char* q, size_t qlen, Pair* pairs, uint32_t cap) {
    uint32_t n = 0;
    size_t i = (qlen > 0 && q[0] == '?') ? 1 : 0;
    while (i < qlen) {
        size_t segStart = i;
        while (i < qlen && q[i] != '&') i++;
        size_t segEnd = i;
        if (i < qlen) i++; /* skip '&' */
        size_t eq = segStart;
        while (eq < segEnd && q[eq] != '=') eq++;
        size_t kraw = eq - segStart;
        size_t vstart = (eq < segEnd) ? eq + 1 : segEnd;
        size_t vraw = segEnd - vstart;
        char* kbuf = malloc(kraw + 1);
        char* vbuf = malloc(vraw + 1);
        if (!kbuf || !vbuf) m_fatal("out of memory");
        size_t kl = 0, vl = 0;
        for (size_t s = segStart; s < segStart + kraw; s++) {
            if (q[s] == '+') kbuf[kl++] = ' ';
            else if (q[s] == '%' && s + 2 < segStart + kraw &&
                     hex_val((unsigned char)q[s + 1]) >= 0 &&
                     hex_val((unsigned char)q[s + 2]) >= 0) {
                kbuf[kl++] = (char)((hex_val((unsigned char)q[s + 1]) << 4) |
                                    hex_val((unsigned char)q[s + 2]));
                s += 2;
            } else kbuf[kl++] = q[s];
        }
        for (size_t s = vstart; s < vstart + vraw; s++) {
            if (q[s] == '+') vbuf[vl++] = ' ';
            else if (q[s] == '%' && s + 2 < vstart + vraw &&
                     hex_val((unsigned char)q[s + 1]) >= 0 &&
                     hex_val((unsigned char)q[s + 2]) >= 0) {
                vbuf[vl++] = (char)((hex_val((unsigned char)q[s + 1]) << 4) |
                                    hex_val((unsigned char)q[s + 2]));
                s += 2;
            } else vbuf[vl++] = q[s];
        }
        if (n >= cap) { free(kbuf); free(vbuf); m_throw_named(vm, "RangeError",
            "URLSearchParams: too many pairs (max %d)", URL_MAX_PAIRS); }
        pairs[n].k = m_string_new(kbuf, (uint32_t)kl);
        pairs[n].v = m_string_new(vbuf, (uint32_t)vl);
        n++;
        free(kbuf); free(vbuf);
    }
    return n;
}

/* serialize pairs with the x-www-form-urlencoded rules (space as '+').
 * Returns a malloc'd, NUL-terminated string (encoded output is ASCII). */
static char* serialize_pairs(const Pair* pairs, uint32_t n) {
    size_t cap = 256, o = 0;
    char* out = malloc(cap);
    if (!out) m_fatal("out of memory");
    out[0] = '\0';
    for (uint32_t i = 0; i < n; i++) {
        char* kb = m_str_utf8dup(pairs[i].k); /* the wire form */
        char* ke = form_encode(kb, strlen(kb));
        free(kb);
        char* vb = m_str_utf8dup(pairs[i].v);
        char* ve = form_encode(vb, strlen(vb));
        free(vb);
        size_t need = o + strlen(ke) + 1 + strlen(ve) + 2;
        if (need > cap) {
            cap = need * 2;
            out = realloc(out, cap);
            if (!out) m_fatal("out of memory");
        }
        o += (size_t)snprintf(out + o, cap - o, "%s%s=%s", i ? "&" : "", ke, ve);
        free(ke); free(ve);
    }
    return out;
}

/* shared URLSearchParams methods proto (attached to the ctor global by
 * init_runtime); internal instances reuse it so `u.searchParams.get`
 * resolves exactly like `new URLSearchParams().get` */
static MObject* usp_methods_proto(VM* vm) {
    static MObject* proto = NULL; /* leaked at boot by design */
    if (!proto) {
        int gi = host_global_index("URLSearchParams");
        if (gi >= 0 && m_is_fn(m_vm_global_at(vm, gi))) {
            FnProp* p = fnprops_find(m_as_fn(m_vm_global_at(vm, gi)));
            if (p) proto = p->proto;
        }
        if (!proto) proto = m_object_new();
    }
    return proto;
}

/* — dot-segment removal (RFC 3986 §5.2.4) for special-scheme paths — */
static void normalize_dot_segments(const char* in, char* out, size_t cap) {
    int leading = in[0] == '/';
    char flat[4200]; /* input paths are capped at ~2048 by the parser */
    size_t flen = strlen(in);
    int hadTrailing = flen > 0 && in[flen - 1] == '/';
    if (flen >= sizeof flat) flen = sizeof flat - 1;
    memcpy(flat, in, flen + 1);
    char* segs[2048];
    char* kept[2048];
    uint32_t ns = 0, k = 0;
    int trailing = 0;
    char* cur = leading ? flat + 1 : flat;
    while (*cur) {
        segs[ns++] = cur;
        char* slash = strchr(cur, '/');
        if (!slash) break;
        *slash = '\0';
        cur = slash + 1;
        if (ns >= 2048) break;
    }
    for (uint32_t i = 0; i < ns; i++) {
        char* s = segs[i];
        if (is_dot_seg(s)) { trailing = 1; continue; }
        if (is_dotdot_seg(s)) { if (k > 0) k--; trailing = 1; continue; }
        kept[k++] = s;
        trailing = 0;
    }
    size_t o = 0;
    if (leading && o + 1 < cap) out[o++] = '/';
    for (uint32_t i = 0; i < k; i++) {
        size_t l = strlen(kept[i]);
        if (o + l + 2 >= cap) { out[0] = '\0'; return; }
        memcpy(out + o, kept[i], l);
        o += l;
        if (i + 1 < k || trailing) out[o++] = '/';
    }
    /* a trailing separator survives normalization ("/a/" -> "/a/") */
    if (hadTrailing && k > 0 && o < cap - 1 && o > 0 && out[o - 1] != '/')
        out[o++] = '/';
    out[o] = '\0';
    if (k == 0 && leading && o == 1) out[1] = '\0'; /* "/" stays "/" */
}

/* — small prop helpers — */
static void uvset(MObject* o, const char* key, const char* val, uint32_t vlen) {
    m_object_set(o, m_ptr_value(m_string_new(key, (uint32_t)strlen(key))),
                 m_ptr_value(m_string_new(val, vlen)));
}
static void uvget(MObject* o, const char* key, char* out, size_t cap) {
    MValue v = m_object_get(o, m_ptr_value(m_string_new(key, (uint32_t)strlen(key))));
    if (!m_is_string(v)) { out[0] = '\0'; return; }
    MString* s = m_as_string(v);
    char* w = m_str_utf8dup(s);
    size_t n = strlen(w) < cap - 1 ? strlen(w) : cap - 1;
    memcpy(out, w, n);
    out[n] = '\0';
    free(w);
}

/* recompute visible search/href on the parent URL from its searchParams'
 * current query — called by every mutating URLSearchParams op */
static void url_refresh_from_params(VM* vm, MObject* parent) {
    (void)vm;
    char scheme[64], host[512], path[2048], q[4096], frag[2048], uinfo[300];
    uvget(parent, "\x01scheme", scheme, sizeof scheme);
    uvget(parent, "\x01userinfo", uinfo, sizeof uinfo);
    uvget(parent, "\x01host", host, sizeof host);
    uvget(parent, "\x01path", path, sizeof path);
    uvget(parent, "\x01" "frag", frag, sizeof frag);
    char a[4];
    uvget(parent, "\x01" "a", a, sizeof a);
    int hasAuth = strcmp(a, "1") == 0;
    q[0] = '\0';
    MValue spv = m_object_get(parent, m_ptr_value(m_string_new("searchParams", 12)));
    if (m_is_obj(spv)) uvget(m_as_obj(spv), "\x01q", q, sizeof q);
    /* visible search */
    if (q[0]) {
        char buf[4096 + 2];
        buf[0] = '?';
        memcpy(buf + 1, q, strlen(q) + 1);
        uvset(parent, "search", buf, (uint32_t)(strlen(q) + 1));
    } else {
        uvset(parent, "search", "", 0);
    }
    /* visible href */
    {
        char href[8192];
        size_t o = 0;
        o += (size_t)snprintf(href + o, sizeof href - o, "%s:", scheme);
        if (hasAuth) o += (size_t)snprintf(href + o, sizeof href - o, "//%s%s%s",
                                            uinfo, uinfo[0] ? "@" : "", host);
        o += (size_t)snprintf(href + o, sizeof href - o, "%s", path);
        if (q[0]) o += (size_t)snprintf(href + o, sizeof href - o, "?%s", q);
        if (frag[0]) (void)snprintf(href + o, sizeof href - o, "#%s", frag);
        uvset(parent, "href", href, (uint32_t)strlen(href));
    }
}

/* create the URLSearchParams instance; when parentUrl != M_UNDEFINED the
 * instance is back-linked so mutations propagate to the URL's props */
static MValue usp_new(VM* vm, const char* query, size_t qlen, MValue parentUrl,
                      MValue target) {
    (void)vm;
    Pair pairs[URL_MAX_PAIRS];
    uint32_t n = parse_query(vm, query, qlen, pairs, URL_MAX_PAIRS);
    char* ser = serialize_pairs(pairs, n);
    MObject* o = m_is_obj(target) ? m_as_obj(target) : m_object_new();
    /* OP_NEW instances already carry the proto; internal ones need it */
    if (!m_is_obj(target)) o->proto = usp_methods_proto(vm);
    uvset(o, "\x01q", ser, (uint32_t)strlen(ser));
    free(ser);
    if (parentUrl != M_UNDEFINED)
        m_object_set(o, m_ptr_value(m_string_new("\x01url", strlen("\x01url"))), parentUrl);
    return m_obj_value(o);
}

/* build a URL instance from parsed parts; target may be the OP_NEW-created
 * instance (proto already wired) or M_UNDEFINED for a fresh bare object */
static MValue url_make(VM* vm, const UrlParts* p, MValue target) {
    MObject* o = m_is_obj(target) ? m_as_obj(target) : m_object_new();
    /* hidden state for the serializer */
    uvset(o, "\x01scheme", p->scheme, (uint32_t)strlen(p->scheme));
    uvset(o, "\x01" "a", p->hasAuth ? "1" : "0", 1);
    uvset(o, "\x01userinfo", p->userinfo, (uint32_t)strlen(p->userinfo));
    uvset(o, "\x01host", p->host, (uint32_t)strlen(p->host));
    uvset(o, "\x01path", p->path, (uint32_t)strlen(p->path));
    uvset(o, "\x01" "frag", p->frag, (uint32_t)strlen(p->frag));
    /* visible props */
    {
        char buf[64];
        snprintf(buf, sizeof buf, "%s:", p->scheme);
        uvset(o, "protocol", buf, (uint32_t)strlen(buf));
    }
    uvset(o, "host", p->host, (uint32_t)strlen(p->host));
    uvset(o, "hostname", p->hostname, (uint32_t)strlen(p->hostname));
    uvset(o, "port", p->port, (uint32_t)strlen(p->port));
    uvset(o, "pathname", p->path, (uint32_t)strlen(p->path));
    if (p->hasAuth && (lower_eq(p->scheme, "http") || lower_eq(p->scheme, "https") ||
                       lower_eq(p->scheme, "ws") || lower_eq(p->scheme, "wss") ||
                       lower_eq(p->scheme, "ftp"))) {
        char buf[600];
        snprintf(buf, sizeof buf, "%s://%s", p->scheme, p->host);
        uvset(o, "origin", buf, (uint32_t)strlen(buf));
    } else {
        uvset(o, "origin", "null", 4);
    }
    /* search / hash */
    if (p->query[0]) {
        char buf[2048 + 2];
        buf[0] = '?';
        memcpy(buf + 1, p->query, strlen(p->query) + 1);
        uvset(o, "search", buf, (uint32_t)(strlen(p->query) + 1));
    } else {
        uvset(o, "search", "", 0);
    }
    if (p->frag[0]) {
        char buf[2048 + 2];
        buf[0] = '#';
        memcpy(buf + 1, p->frag, strlen(p->frag) + 1);
        uvset(o, "hash", buf, (uint32_t)(strlen(p->frag) + 1));
    } else {
        uvset(o, "hash", "", 0);
    }
    /* the shared searchParams child, bound back to this URL */
    MValue self = m_obj_value(o);
    MValue usp = usp_new(vm, p->query, strlen(p->query), self, M_UNDEFINED);
    m_object_set(o, m_ptr_value(m_string_new("searchParams", 12)), usp);
    /* initial href */
    {
        char href[8192];
        size_t oo = 0;
        oo += (size_t)snprintf(href + oo, sizeof href - oo, "%s:", p->scheme);
        if (p->hasAuth) oo += (size_t)snprintf(href + oo, sizeof href - oo, "//%s%s%s",
                                                p->userinfo, p->userinfo[0] ? "@" : "", p->host);
        oo += (size_t)snprintf(href + oo, sizeof href - oo, "%s", p->path);
        if (p->query[0]) oo += (size_t)snprintf(href + oo, sizeof href - oo, "?%s", p->query);
        if (p->frag[0]) (void)snprintf(href + oo, sizeof href - oo, "#%s", p->frag);
        uvset(o, "href", href, (uint32_t)strlen(href));
    }
    return m_obj_value(o);
}

/* parse an absolute URL (no base needed) */
static int parse_absolute_body(const char* input, size_t len, size_t i, UrlParts* p);
static int parse_absolute_scheme(const char* input, size_t len, UrlParts* p) {
    char c0 = input[0];
    if (!((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z'))) return -1;
    size_t i = 0;
    while (i < len) {
        char c = input[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.') i++;
        else break;
    }
    if (i >= len || input[i] != ':') return -1;
    size_t slen = i;
    if (slen >= sizeof p->scheme) return -1;
    for (size_t k = 0; k < slen; k++) {
        char c = input[k];
        p->scheme[k] = (char)((c >= 'A' && c <= 'Z') ? c + 32 : c);
    }
    p->scheme[slen] = '\0';
    p->isSpecial = is_special_scheme(p->scheme);
    i++; /* past ':' */
    if (p->isSpecial) {
        /* WHATWG special-scheme law: a run of '/' and '\\' after the
         * scheme is the authority opener — zero slashes still opens one
         * ("https:x.com" is "https://x.com/"). Backslashes count as
         * path separators everywhere (node) */
        size_t rlen = len - i;
        size_t lead = 0;
        while (lead < rlen &&
               (input[i + lead] == '/' || input[i + lead] == '\\')) lead++;
        const char* body = input + i + lead;
        size_t blen = rlen - lead;
        if (lower_eq(p->scheme, "file")) {
            /* file never throws: backslash is a slash; the slash run
             * after the scheme collapses so "file:/x", "file://x",
             * "file:///x" and "file:" all land on file:/// + remainder;
             * localhost normalizes to an empty host (node) */
            size_t extra = (lead >= 2) ? lead - 2 : 1;
            size_t rlen2 = rlen - lead;
            char* fs = malloc(rlen2 + 1);
            if (!fs) m_fatal("out of memory");
            for (size_t k = 0; k < rlen2; k++) {
                char c = body[k];
                fs[k] = (c == '\\') ? '/' : c;
            }
            fs[rlen2] = '\0';
            char* rw = malloc(slen + 3 + extra + rlen2 + 1);
            if (!rw) m_fatal("out of memory");
            memcpy(rw, p->scheme, slen);
            rw[slen] = ':'; rw[slen + 1] = '/'; rw[slen + 2] = '/';
            size_t o = slen + 3;
            for (size_t k = 0; k < extra; k++) rw[o++] = '/';
            memcpy(rw + o, fs, rlen2 + 1);
            int rc = parse_absolute_body(rw, slen + 3 + extra + rlen2, slen + 1, p);
            free(rw);
            free(fs);
            if (rc == 0 && lower_eq(p->hostname, "localhost")) {
                p->hostname[0] = '\0';
                p->host[0] = '\0';
            }
            return rc;
        }
        if (blen == 0 || body[0] == '?' || body[0] == '#')
            return -1; /* special scheme with no host */
        char* rw = malloc(slen + 3 + blen + 1);
        if (!rw) m_fatal("out of memory");
        memcpy(rw, p->scheme, slen);
        rw[slen] = ':'; rw[slen + 1] = '/'; rw[slen + 2] = '/';
        for (size_t k = 0; k < blen; k++) {
            char c = body[k];
            rw[slen + 3 + k] = (c == '\\') ? '/' : c;
        }
        rw[slen + 3 + blen] = '\0';
        int rc = parse_absolute_body(rw, slen + 3 + blen, slen + 1, p);
        free(rw);
        return rc;
    }
    return parse_absolute_body(input, len, i, p);
}
static int parse_absolute(const char* input, size_t len, UrlParts* p) {
    memset(p, 0, sizeof *p);
    if (len == 0) return -1;
    /* strip ASCII TAB/LF/CR, trim leading/trailing C0 controls (node) */
    char* san = malloc(len + 1);
    if (!san) m_fatal("out of memory");
    size_t sl = sanitize_url_input(input, len, san);
    if (sl == 0) { free(san); return -1; }
    int rc = parse_absolute_scheme(san, sl, p);
    free(san);
    return rc;
}
static int parse_absolute_body(const char* input, size_t len, size_t i, UrlParts* p) {
    size_t rest = i, end = len;
    size_t hashAt = (size_t)-1, queryAt = (size_t)-1;
    for (size_t k = i; k < len; k++) {
        if (input[k] == '#') { hashAt = k; break; }
    }
    if (hashAt != (size_t)-1) end = hashAt;
    for (size_t k = i; k < end; k++) {
        if (input[k] == '?') { queryAt = k; break; }
    }
    size_t pathEnd = (queryAt != (size_t)-1) ? queryAt : end;
    if (queryAt != (size_t)-1) {
        size_t qs = queryAt + 1, qe = end;
        char* eq = qf_encode(input + qs, qe - qs, 0, p->isSpecial);
        size_t el = strlen(eq);
        int tooLong = el >= sizeof p->query;
        if (!tooLong) memcpy(p->query, eq, el + 1);
        free(eq);
        if (tooLong) return -1;
    } else p->query[0] = '\0';
    if (hashAt != (size_t)-1) {
        size_t fs = hashAt + 1;
        char* ef = qf_encode(input + fs, len - fs, 1, p->isSpecial);
        size_t el = strlen(ef);
        int tooLong = el >= sizeof p->frag;
        if (!tooLong) memcpy(p->frag, ef, el + 1);
        free(ef);
        if (tooLong) return -1;
    } else p->frag[0] = '\0';
    size_t body = rest, bodyEnd = pathEnd;
    if (bodyEnd - body >= 2 && input[body] == '/' && input[body + 1] == '/') {
        p->hasAuth = 1;
        size_t a = body + 2, ae = bodyEnd;
        size_t authEnd = a;
        while (authEnd < ae && input[authEnd] != '/') authEnd++;
        size_t hostStart = a, hostEnd = authEnd;
        {
            size_t at = (size_t)-1;
            for (size_t k = a; k < authEnd; k++) if (input[k] == '@') at = k;
            if (at != (size_t)-1) {
                hostStart = at + 1;
                /* preserve the userinfo (parsed, encoded, emitted in
                 * href) instead of silently dropping credentials */
                size_t ul = at - a;
                char* ue = userinfo_build(input + a, ul);
                size_t el = strlen(ue);
                if (el >= sizeof p->userinfo) { free(ue); return -1; }
                memcpy(p->userinfo, ue, el + 1);
                free(ue);
            }
        }
        size_t hs = hostStart, he = hostEnd;
        size_t portStart = (size_t)-1;
        if (hs < he && input[hs] == '[') {
            size_t close = hs;
            while (close < he && input[close] != ']') close++;
            if (close >= he) return -1; /* unterminated '[' */
            if (close + 1 < he) {
                if (input[close + 1] != ':') return -1;
                portStart = close + 2;
            }
            he = close + 1; /* hostname includes the brackets */
        } else {
            size_t colon = (size_t)-1;
            for (size_t k = hs; k < he; k++) if (input[k] == ':') colon = k;
            if (colon != (size_t)-1) { portStart = colon + 1; he = colon; }
        }
        size_t hl = he - hs;
        if (hl >= sizeof p->hostname) return -1;
        for (size_t k = 0; k < hl; k++) {
            char c = input[hs + k];
            p->hostname[k] = (char)((c >= 'A' && c <= 'Z') ? c + 32 : c);
        }
        p->hostname[hl] = '\0';
        /* C0 controls, space, DEL and non-ASCII are never valid in a
         * host (node throws "Invalid URL" for every scheme) */
        for (size_t k = 0; k < hl; k++) {
            unsigned char c = (unsigned char)p->hostname[k];
            if (c <= 0x20 || c >= 0x7F) return -1;
        }
        if (portStart != (size_t)-1) {
            size_t pl = hostEnd - portStart;
            if (pl == 0) {
                p->port[0] = '\0';
            } else {
                if (pl >= sizeof p->port) return -1;
                uint64_t pv = 0;
                for (size_t k = 0; k < pl; k++) {
                    char c = input[portStart + k];
                    if (c < '0' || c > '9') return -1;
                    pv = pv * 10 + (uint64_t)(c - '0');
                    if (pv > 65535) return -1; /* out of range: refuse */
                }
                for (size_t k = 0; k < pl; k++) p->port[k] = input[portStart + k];
                p->port[pl] = '\0';
            }
        } else p->port[0] = '\0';
        snprintf(p->host, sizeof p->host, "%s%s%s", p->hostname,
                 p->port[0] ? ":" : "", p->port);
        size_t rem = authEnd, rl = bodyEnd - rem;
        if (rl == 0) { p->path[0] = '/'; p->path[1] = '\0'; }
        else {
            char* enc = ws_path_encode(input + rem, rl);
            size_t el = strlen(enc);
            if (el >= sizeof p->path) { free(enc); return -1; }
            memcpy(p->path, enc, el + 1);
            free(enc);
        }
        {
            char norm[2048];
            normalize_dot_segments(p->path, norm, sizeof norm);
            memcpy(p->path, norm, strlen(norm) + 1);
        }
        return 0;
    }
    /* opaque path vs real path without authority: a path starting
     * with '/' is base-URL (encode + normalize); otherwise the path is
     * an opaque string (foo:bar baz keeps its literal space) */
    p->hasAuth = 0;
    p->host[0] = '\0';
    p->hostname[0] = '\0';
    p->port[0] = '\0';
    {
        size_t rl = bodyEnd - rest;
        int realPath = (rl > 0 && input[rest] == '/');
        char* enc = realPath ? ws_path_encode(input + rest, rl)
                             : opaque_encode(input + rest, rl);
        size_t el = strlen(enc);
        if (el >= sizeof p->path) { free(enc); return -1; }
        memcpy(p->path, enc, el + 1);
        free(enc);
        if (realPath) {
            char norm[2048];
            normalize_dot_segments(p->path, norm, sizeof norm);
            memcpy(p->path, norm, strlen(norm) + 1);
        }
    }
    return 0;
}

/* resolve a relative reference against an already-parsed absolute base */
static int resolve_relative(const char* input, size_t len,
                            const UrlParts* base, UrlParts* out) {
    memcpy(out, base, sizeof *out); /* inherit scheme/host/etc by default */
    /* fragment-only reference */
    if (len > 0 && input[0] == '#') {
        size_t fl = len - 1;
        char* ef = qf_encode(input + 1, fl, 1, out->isSpecial);
        size_t el = strlen(ef);
        if (el >= sizeof out->frag) { free(ef); return -1; }
        memcpy(out->frag, ef, el + 1);
        free(ef);
        return 0;
    }
    size_t bodyEnd = len, hashAt = (size_t)-1, queryAt = (size_t)-1;
    for (size_t k = 0; k < len; k++) {
        if (input[k] == '#') { hashAt = k; break; }
    }
    if (hashAt != (size_t)-1) bodyEnd = hashAt;
    for (size_t k = 0; k < bodyEnd; k++) {
        if (input[k] == '?') { queryAt = k; break; }
    }
    size_t pathEnd = (queryAt != (size_t)-1) ? queryAt : bodyEnd;
    if (hashAt != (size_t)-1) {
        size_t fs = hashAt + 1;
        char* ef = qf_encode(input + fs, len - fs, 1, out->isSpecial);
        size_t el = strlen(ef);
        if (el >= sizeof out->frag) { free(ef); return -1; }
        memcpy(out->frag, ef, el + 1);
        free(ef);
    } else out->frag[0] = '\0';
    if (queryAt != (size_t)-1) {
        size_t qs = queryAt + 1, qe = bodyEnd;
        char* eq = qf_encode(input + qs, qe - qs, 0, out->isSpecial);
        size_t el = strlen(eq);
        if (el >= sizeof out->query) { free(eq); return -1; }
        memcpy(out->query, eq, el + 1);
        free(eq);
    } else if (pathEnd == 0) {
        /* no '?' and no path bytes: the base query is inherited */
    } else {
        /* path-bearing ref without '?': the base query is dropped */
        out->query[0] = '\0';
    }
    /* opaque (cannot-be-a-base) base: only a fragment-only ref
     * (handled above) resolves against it — everything else invalid */
    if (!out->hasAuth && out->path[0] != '/')
        return -1;
    /* no path bytes in the ref: the base path is inherited (the query
     * was inherited above unless the ref carries '?'); only '#' can
     * have changed the fragment */
    if (pathEnd == 0) return 0;
    /* scheme-relative //authority */
    if (pathEnd >= 2 && input[0] == '/' && input[1] == '/') {
        char abs[URL_MAX_INPUT + 64];
        int w = snprintf(abs, sizeof abs, "%s:", out->scheme);
        if (w <= 0 || (size_t)w + pathEnd + (len - bodyEnd) >= sizeof abs) return -1;
        memcpy(abs + w, input, pathEnd);
        memcpy(abs + w + pathEnd, input + bodyEnd, len - bodyEnd);
        abs[(size_t)w + pathEnd + (len - bodyEnd)] = '\0';
        return parse_absolute(abs, (size_t)w + pathEnd + (len - bodyEnd), out);
    }
    /* absolute path */
    if (pathEnd > 0 && input[0] == '/') {
        {
            char* enc = ws_path_encode(input, pathEnd);
            size_t el = strlen(enc);
            if (el >= sizeof out->path) { free(enc); return -1; }
            memcpy(out->path, enc, el + 1);
            free(enc);
        }
        {
            char norm[2048];
            normalize_dot_segments(out->path, norm, sizeof norm);
            memcpy(out->path, norm, strlen(norm) + 1);
        }
        return 0;
    }
    /* relative path: merge against the base path up to its last '/' */
    {
        char merged[URL_MAX_INPUT + 2048 + 1];
        const char* basePath = out->path[0] ? out->path : "/";
        size_t slash = strlen(basePath);
        while (slash > 0 && basePath[slash - 1] != '/') slash--;
        size_t bl = slash;           /* includes the trailing '/' */
        char* enc = ws_path_encode(input, pathEnd);
        size_t el = strlen(enc);
        if (bl + el >= sizeof merged) { free(enc); return -1; }
        memcpy(merged, basePath, bl);
        memcpy(merged + bl, enc, el);
        merged[bl + el] = '\0';
        free(enc);
        {
            char norm[2048 + 2048];
            if (bl + el >= sizeof norm) return -1;
            normalize_dot_segments(merged, norm, sizeof norm);
            memcpy(out->path, norm, strlen(norm) + 1);
        }
        return 0;
    }
}

int m_url_parse_absolute(const char* input, size_t len, UrlParts* out) {
    return parse_absolute(input, len, out);
}

/* full parse of (input, base) — base may be null */
static int parse_url(const char* input, size_t len, const char* base,
                     size_t baseLen, UrlParts* out) {
    if (len > URL_MAX_INPUT) return -1;
    for (size_t i = 0; i < len; i++) if (input[i] == '\0') return -1;
    /* WHATWG strips TAB/LF/CR and trims leading/trailing C0 controls
     * from the input before parsing */
    char* inSan = malloc(len + 1);
    if (!inSan) m_fatal("out of memory");
    size_t inLen = sanitize_url_input(input, len, inSan);
    /* inLen may be 0: the empty (or C0-only) ref resolves against the
     * base — node: new URL("", base) succeeds */
    /* WHATWG parses the base first — an invalid base fails the parse
     * even when the input is absolute */
    UrlParts bp;
    int rc;
    if (base) {
        if (baseLen > URL_MAX_INPUT) { free(inSan); return -1; }
        for (size_t i = 0; i < baseLen; i++) if (base[i] == '\0') { free(inSan); return -1; }
        char* baseSan = malloc(baseLen + 1);
        if (!baseSan) m_fatal("out of memory");
        size_t bLen = sanitize_url_input(base, baseLen, baseSan);
        int baseOk = (bLen > 0 && parse_absolute(baseSan, bLen, &bp) == 0);
        free(baseSan);
        if (!baseOk) { free(inSan); return -1; }
    }
    if (parse_absolute(inSan, inLen, out) == 0) rc = 0;
    else if (!base) rc = -1;
    else rc = resolve_relative(inSan, inLen, &bp, out);
    free(inSan);
    return rc;
}

/* — the URL constructor — */
static MValue native_url_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "Invalid URL");
    MString* in = m_as_string(args[0]);
    MString* base = NULL;
    if (argc >= 2 && args[1] != M_UNDEFINED) {
        if (!m_is_string(args[1]))
            m_throw_named(vm, "TypeError", "Invalid URL");
        base = m_as_string(args[1]);
    }
    UrlParts p;
    char* inW = m_str_utf8dup(in);
    char* baseW = base ? m_str_utf8dup(base) : NULL;
    int pr = parse_url(inW, strlen(inW), baseW, baseW ? strlen(baseW) : 0, &p);
    free(inW);
    free(baseW);
    if (pr != 0)
        m_throw_named(vm, "TypeError", "Invalid URL");
    /* construct mode: OP_NEW created the instance with the URL methods
     * proto already wired; plain call mode (documented nuance, like
     * RegExp) returns a bare object */
    return url_make(vm, &p, m_is_obj(thisv) ? thisv : M_UNDEFINED);
}

/* — the URLSearchParams constructor — */
static MValue native_urlsearchparams_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    const char* q = "";
    size_t qlen = 0;
    int qDup = 0;
    if (argc >= 1 && args[0] != M_UNDEFINED) {
        if (!m_is_string(args[0]))
            m_throw_named(vm, "TypeError", "URLSearchParams: expected a query string");
        MString* s = m_as_string(args[0]);
        q = m_str_utf8dup(s); /* freed after usp_new */
        qDup = 1;
        qlen = strlen(q);
    }
    if (qlen > URL_MAX_INPUT) {
        if (qDup) free((void*)q);
        m_throw_named(vm, "RangeError", "URLSearchParams: query string too long");
    }
    /* OP_NEW instance (proto wired) is used directly when present —
     * documented plain-call nuance otherwise */
    MValue r = usp_new(vm, q, qlen, M_UNDEFINED, m_is_obj(thisv) ? thisv : M_UNDEFINED);
    if (qDup) free((void*)q);
    return r;
}

/* validate the receiver and hand back the internal object */
static MObject* usp_this(VM* vm, MValue thisv, const char* who) {
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "%s called on a non-URLSearchParams receiver", who);
    return m_as_obj(thisv);
}
static char* usp_query(VM* vm, MObject* o, size_t* lenOut) {
    MValue v = m_object_get(o, m_ptr_value(m_string_new("\x01q", strlen("\x01q"))));
    if (!m_is_string(v)) m_throw_named(vm, "TypeError", "URLSearchParams: not initialized");
    MString* s = m_as_string(v);
    char* dup = m_str_utf8dup(s);
    if (lenOut) *lenOut = strlen(dup);
    return dup;
}
/* store a freshly serialized query and refresh the bound parent URL */
static void usp_store(VM* vm, MObject* o, const char* q, size_t qlen) {
    uvset(o, "\x01q", q, (uint32_t)qlen);
    MValue p = m_object_get(o, m_ptr_value(m_string_new("\x01url", strlen("\x01url"))));
    if (m_is_obj(p)) url_refresh_from_params(vm, m_as_obj(p));
}
static int pair_eq(MString* a, MString* b) {
    return a->len == b->len &&
           memcmp(a->units, b->units, (size_t)a->len * sizeof(uint16_t)) == 0;
}

static MValue native_usp_get(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MObject* o = usp_this(vm, thisv, "URLSearchParams.prototype.get");
    if (argc < 1 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "URLSearchParams.get: expected a name");
    MString* name = m_as_string(args[0]);
    size_t qlen;
    char* q = usp_query(vm, o, &qlen);
    Pair pairs[URL_MAX_PAIRS];
    uint32_t n = parse_query(vm, q, qlen, pairs, URL_MAX_PAIRS);
    free(q);
    for (uint32_t i = 0; i < n; i++)
        if (pair_eq(pairs[i].k, name))
            return m_ptr_value(pairs[i].v);
    return M_NULL;
}
static MValue native_usp_has(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MObject* o = usp_this(vm, thisv, "URLSearchParams.prototype.has");
    if (argc < 1 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "URLSearchParams.has: expected a name");
    MString* name = m_as_string(args[0]);
    size_t qlen;
    char* q = usp_query(vm, o, &qlen);
    Pair pairs[URL_MAX_PAIRS];
    uint32_t n = parse_query(vm, q, qlen, pairs, URL_MAX_PAIRS);
    free(q);
    for (uint32_t i = 0; i < n; i++)
        if (pair_eq(pairs[i].k, name)) return M_TRUE;
    return M_FALSE;
}
static MValue native_usp_set(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MObject* o = usp_this(vm, thisv, "URLSearchParams.prototype.set");
    if (argc < 2 || !m_is_string(args[0]) || !m_is_string(args[1]))
        m_throw_named(vm, "TypeError", "URLSearchParams.set: expected string name and value");
    MString* name = m_as_string(args[0]);
    MString* value = m_as_string(args[1]);
    size_t qlen;
    char* q = usp_query(vm, o, &qlen);
    Pair pairs[URL_MAX_PAIRS];
    uint32_t n = parse_query(vm, q, qlen, pairs, URL_MAX_PAIRS);
    free(q);
    int seen = -1;
    uint32_t w = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (pair_eq(pairs[i].k, name)) {
            if (seen < 0) {
                seen = (int)w;
                pairs[w].k = name;
                pairs[w].v = value;
                w++;
            } /* else drop the duplicate */
        } else {
            if (w != i) pairs[w] = pairs[i];
            w++;
        }
    }
    if (seen < 0) {
        if (w >= URL_MAX_PAIRS)
            m_throw_named(vm, "RangeError", "URLSearchParams: too many pairs");
        pairs[w].k = name;
        pairs[w].v = value;
        w++;
    }
    char* ser = serialize_pairs(pairs, w);
    usp_store(vm, o, ser, strlen(ser));
    free(ser);
    return M_UNDEFINED;
}
static MValue native_usp_append(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MObject* o = usp_this(vm, thisv, "URLSearchParams.prototype.append");
    if (argc < 2 || !m_is_string(args[0]) || !m_is_string(args[1]))
        m_throw_named(vm, "TypeError", "URLSearchParams.append: expected string name and value");
    MString* name = m_as_string(args[0]);
    MString* value = m_as_string(args[1]);
    size_t qlen;
    char* q = usp_query(vm, o, &qlen);
    Pair pairs[URL_MAX_PAIRS];
    uint32_t n = parse_query(vm, q, qlen, pairs, URL_MAX_PAIRS);
    free(q);
    if (n >= URL_MAX_PAIRS)
        m_throw_named(vm, "RangeError", "URLSearchParams: too many pairs");
    pairs[n].k = name;
    pairs[n].v = value;
    char* ser = serialize_pairs(pairs, n + 1);
    usp_store(vm, o, ser, strlen(ser));
    free(ser);
    return M_UNDEFINED;
}
static MValue native_usp_delete(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MObject* o = usp_this(vm, thisv, "URLSearchParams.prototype.delete");
    if (argc < 1 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "URLSearchParams.delete: expected a name");
    MString* name = m_as_string(args[0]);
    size_t qlen;
    char* q = usp_query(vm, o, &qlen);
    Pair pairs[URL_MAX_PAIRS];
    uint32_t n = parse_query(vm, q, qlen, pairs, URL_MAX_PAIRS);
    free(q);
    uint32_t w = 0;
    for (uint32_t i = 0; i < n; i++)
        if (!pair_eq(pairs[i].k, name)) pairs[w++] = pairs[i];
    char* ser = serialize_pairs(pairs, w);
    usp_store(vm, o, ser, strlen(ser));
    free(ser);
    return M_UNDEFINED;
}
static MValue native_usp_forEach(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MObject* o = usp_this(vm, thisv, "URLSearchParams.prototype.forEach");
    if (argc < 1 || !m_is_fn(args[0]))
        m_throw_named(vm, "TypeError", "URLSearchParams.forEach: callback must be a function");
    MValue cb = args[0];
    MValue thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    MValue selfV = m_obj_value(o);
    size_t qlen;
    char* q = usp_query(vm, o, &qlen);
    Pair pairs[URL_MAX_PAIRS];
    uint32_t n = parse_query(vm, q, qlen, pairs, URL_MAX_PAIRS);
    free(q);
    for (uint32_t i = 0; i < n; i++) {
        MValue argv[3] = {m_ptr_value(pairs[i].v), m_ptr_value(pairs[i].k), selfV};
        m_call_value(vm, cb, thisArg, argv, 3);
    }
    return M_UNDEFINED;
}
static MValue native_usp_toString(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    MObject* o = usp_this(vm, thisv, "URLSearchParams.prototype.toString");
    size_t qlen;
    char* q = usp_query(vm, o, &qlen);
    MValue out = m_ptr_value(m_string_new(q, (uint32_t)qlen));
    free(q);
    return out;
}

/* — URL methods — */
static MValue native_url_toString(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc; (void)vm;
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "URL.prototype.toString called on a non-URL receiver");
    MObject* o = m_as_obj(thisv);
    MValue v = m_object_get(o, m_ptr_value(m_string_new("href", 4)));
    if (m_is_string(v)) return v;
    return m_ptr_value(m_string_new("", 0));
}

/* — node:url module fns — */
static MValue native_file_url_to_path(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 1 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "fileURLToPath: expected a file URL string");
    MString* in = m_as_string(args[0]);
    char* inW = m_str_utf8dup(in);
    UrlParts p;
    int pr = parse_url(inW, strlen(inW), NULL, 0, &p);
    free(inW);
    if (pr != 0)
        m_throw_named(vm, "TypeError", "fileURLToPath: invalid URL");
    if (!lower_eq(p.scheme, "file"))
        m_throw_named(vm, "TypeError", "fileURLToPath: URL must be a file URL");
    if (p.host[0] && !lower_eq(p.host, "localhost"))
        m_throw_named(vm, "TypeError", "fileURLToPath: network file URLs are not supported");
    char dec[2048];
    size_t n = pct_decode(p.path, 0, strlen(p.path), dec, sizeof dec);
    return m_ptr_value(m_string_new(dec, (uint32_t)n));
}
static MValue native_path_to_file_url(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 1 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "pathToFileURL: expected a path string");
    MString* in = m_as_string(args[0]);
    char abs[4096];
    char* inW = m_str_utf8dup(in); /* a POSIX path: the UTF-8 boundary */
    size_t inLen = strlen(inW);
    if (inLen == 0 || inW[0] != '/') {
        char cwd[2048];
        if (!getcwd(cwd, sizeof cwd)) {
            free(inW);
            m_throw_named(vm, "Error", "pathToFileURL: getcwd failed");
        }
        snprintf(abs, sizeof abs, "%s/%s", cwd, inW);
    } else {
        if (inLen >= sizeof abs) {
            free(inW);
            m_throw_named(vm, "RangeError", "pathToFileURL: path too long");
        }
        memcpy(abs, inW, inLen);
        abs[inLen] = '\0';
    }
    free(inW);
    /* normalize literal dot segments first, then percent-encode */
    char norm[2048];
    normalize_dot_segments(abs, norm, sizeof norm);
    char* enc = path_encode(norm, strlen(norm));
    UrlParts p;
    memset(&p, 0, sizeof p);
    memcpy(p.scheme, "file", 5);
    p.isSpecial = 1;
    p.hasAuth = 1;          /* file URLs serialize as file:///path */
    p.host[0] = '\0';
    p.hostname[0] = '\0';
    p.port[0] = '\0';
    memcpy(p.path, enc, strlen(enc) + 1);
    p.query[0] = '\0';
    p.frag[0] = '\0';
    MValue url = url_make(vm, &p, M_UNDEFINED);
    free(enc);
    return url;
}

/* — node:os natives — */
/* — os compat additions (0.1.7) — tmpdir/homedir/cpus/networkInterfaces/
 * availableParallelism/endianness/type/release/version/machine/userInfo.
 * Raw OS counters, exactly node's shape and units; EOL/devNull are
 * namespace constants injected by the module init (modules.c). */
static MValue native_os_tmpdir(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    const char* t = getenv("TMPDIR");
    if (!t || !*t) t = "/tmp";
    return m_ptr_value(m_string_new(t, (uint32_t)strlen(t)));
}
static MValue native_os_homedir(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    const char* h = getenv("HOME");
    if (!h || !*h) {
        struct passwd* pw = getpwuid(getuid());
        if (pw && pw->pw_dir) h = pw->pw_dir;
    }
    if (!h) h = "";
    return m_ptr_value(m_string_new(h, (uint32_t)strlen(h)));
}
static MValue native_os_endianness(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return m_ptr_value(m_string_new("BE", 2));
#else
    return m_ptr_value(m_string_new("LE", 2));
#endif
}
static MValue native_os_type(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    struct utsname u;
    if (uname(&u) != 0) return m_ptr_value(m_string_new("unknown", 7));
    return m_ptr_value(m_string_new(u.sysname, (uint32_t)strlen(u.sysname)));
}
static MValue native_os_release(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    struct utsname u;
    if (uname(&u) != 0) return m_ptr_value(m_string_new("unknown", 7));
    return m_ptr_value(m_string_new(u.release, (uint32_t)strlen(u.release)));
}
static MValue native_os_version(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    struct utsname u;
    if (uname(&u) != 0) return m_ptr_value(m_string_new("unknown", 7));
    return m_ptr_value(m_string_new(u.version, (uint32_t)strlen(u.version)));
}
static MValue native_os_machine(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    struct utsname u;
    if (uname(&u) != 0) return m_ptr_value(m_string_new("unknown", 7));
    return m_ptr_value(m_string_new(u.machine, (uint32_t)strlen(u.machine)));
}
static MValue native_os_user_info(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    struct passwd* pw = getpwuid(getuid());
    MObject* o = m_object_new();
    if (pw) {
        m_object_set(o, m_ptr_value(m_string_new("uid", 3)),
                     m_number_value((double)pw->pw_uid));
        m_object_set(o, m_ptr_value(m_string_new("gid", 3)),
                     m_number_value((double)pw->pw_gid));
        m_object_set(o, m_ptr_value(m_string_new("username", 8)),
                     m_ptr_value(m_string_new(pw->pw_name, (uint32_t)strlen(pw->pw_name))));
        m_object_set(o, m_ptr_value(m_string_new("homedir", 7)),
                     m_ptr_value(m_string_new(pw->pw_dir, (uint32_t)strlen(pw->pw_dir))));
        m_object_set(o, m_ptr_value(m_string_new("shell", 5)),
                     m_ptr_value(m_string_new(pw->pw_shell ? pw->pw_shell : "",
                        (uint32_t)strlen(pw->pw_shell ? pw->pw_shell : ""))));
    } else {
        m_object_set(o, m_ptr_value(m_string_new("uid", 3)), m_number_value((double)getuid()));
        m_object_set(o, m_ptr_value(m_string_new("gid", 3)), m_number_value((double)getgid()));
        m_object_set(o, m_ptr_value(m_string_new("username", 8)), m_ptr_value(m_string_new("", 0)));
        m_object_set(o, m_ptr_value(m_string_new("homedir", 7)), m_ptr_value(m_string_new("", 0)));
        m_object_set(o, m_ptr_value(m_string_new("shell", 5)), m_ptr_value(m_string_new("", 0)));
    }
    return m_obj_value(o);
}
static MValue native_os_available_parallelism(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
#if defined(__APPLE__)
    uint32_t n = 1;
    size_t len = sizeof n;
    if (sysctlbyname("hw.logicalcpu", &n, &len, NULL, 0) != 0) {
        int c = sysconf(_SC_NPROCESSORS_ONLN);
        if (c > 0) n = (uint32_t)c;
    }
    return m_number_value((double)n);
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return m_number_value((double)(n > 0 ? n : 1));
#endif
}
#if defined(__APPLE__)
static void os_cpu_model_darwin(char* out, size_t outLen) {
    size_t len = outLen;
    if (sysctlbyname("machdep.cpu.brand_string", out, &len, NULL, 0) != 0 || !*out) {
        const char* fallback = "unknown";
        memcpy(out, fallback, strlen(fallback) + 1);
    }
}
static MValue native_os_cpus(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    char model[256] = "unknown";
    os_cpu_model_darwin(model, sizeof model);
    uint32_t ncpu = 1;
    {
        size_t nlen = sizeof ncpu;
        if (sysctlbyname("hw.logicalcpu", &ncpu, &nlen, NULL, 0) != 0) {
            long c = sysconf(_SC_NPROCESSORS_ONLN);
            if (c > 0) ncpu = (uint32_t)c;
        }
    }
    uint64_t freq = 0;
    size_t flen = sizeof freq;
    if (sysctlbyname("hw.cpufrequency_max", &freq, &flen, NULL, 0) != 0)
        if (sysctlbyname("hw.cpufrequency", &freq, &flen, NULL, 0) != 0)
            freq = 2400000000ULL;
    uint32_t speed = (uint32_t)(freq / 1000000);
    /* mach tick counters per CPU — node reports raw host_processor_info */
    MArray* out = m_array_new();
    natural_t n = 0;
    processor_info_array_t cpuInfo = NULL;
    mach_msg_type_number_t infoCnt = 0;
    kern_return_t kr = host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO,
                                           &n, &cpuInfo, &infoCnt);
    for (uint32_t i = 0; i < ncpu; i++) {
        MObject* cpu = m_object_new();
        m_object_set(cpu, m_ptr_value(m_string_new("model", 5)),
                     m_ptr_value(m_string_new(model, (uint32_t)strlen(model))));
        m_object_set(cpu, m_ptr_value(m_string_new("speed", 5)), m_number_value((double)speed));
        MObject* t = m_object_new();
        static const char* kStates[] = {"user", "nice", "sys", "idle"};
        for (int s = 0; s < 4; s++) {
            unsigned long long v = 0;
            if (kr == KERN_SUCCESS && cpuInfo && i < n)
                v = (unsigned long long)cpuInfo[CPU_STATE_MAX * (int)i + s];
            m_object_set(t, m_ptr_value(m_string_new(kStates[s], (uint32_t)strlen(kStates[s]))),
                         m_number_value((double)v));
        }
        m_object_set(t, m_ptr_value(m_string_new("irq", 3)), m_number_value(0));
        m_object_set(cpu, m_ptr_value(m_string_new("times", 5)), m_obj_value(t));
        m_array_set(out, out->len, m_obj_value(cpu));
    }
    if (kr == KERN_SUCCESS && cpuInfo)
        vm_deallocate(mach_task_self(), (vm_address_t)cpuInfo, (vm_size_t)infoCnt * sizeof(integer_t));
    return m_arr_value(out);
}
#else
static MValue native_os_cpus(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    char model[256] = "unknown";
    double speed = 0;
    FILE* f = fopen("/proc/cpuinfo", "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof line, f)) {
            char* p;
            if ((p = strstr(line, "model name"))) {
                char* colon = strchr(p, ':');
                if (colon) {
                    char* v = colon + 1;
                    while (*v == ' ' || *v == '\t') v++;
                    v[strcspn(v, "\n")] = '\0';
                    size_t n = strlen(v);
                    if (n >= sizeof model) n = sizeof model - 1;
                    memcpy(model, v, n); model[n] = '\0';
                }
            } else if ((p = strstr(line, "cpu MHz"))) {
                char* colon = strchr(p, ':');
                speed = colon ? strtod(colon + 1, NULL) : 0;
            }
        }
        fclose(f);
    }
    /* per-cpu jiffies from /proc/stat — node reports raw counters */
    struct { char name[16]; unsigned long long user, nice, sys, idle, iowait, irq, softirq; } cpus[64];
    uint32_t ncpus = 0;
    f = fopen("/proc/stat", "r");
    if (f) {
        char line[512];
        while (ncpus < 64 && fgets(line, sizeof line, f)) {
            if (memcmp(line, "cpu", 3) != 0 || line[3] == ' ') continue;
            unsigned long long u, ni, sy, id, io, ir, so;
            if (sscanf(line, "%15s %llu %llu %llu %llu %llu %llu %llu",
                       cpus[ncpus].name, &u, &ni, &sy, &id, &io, &ir, &so) >= 8) {
                cpus[ncpus].user = u; cpus[ncpus].nice = ni; cpus[ncpus].sys = sy;
                cpus[ncpus].idle = id; cpus[ncpus].iowait = io;
                cpus[ncpus].irq = ir + so;
                ncpus++;
            }
        }
        fclose(f);
    }
    MArray* out = m_array_new();
    for (uint32_t i = 0; i < ncpus; i++) {
        MObject* cpu = m_object_new();
        m_object_set(cpu, m_ptr_value(m_string_new("model", 5)),
                     m_ptr_value(m_string_new(model, (uint32_t)strlen(model))));
        m_object_set(cpu, m_ptr_value(m_string_new("speed", 5)), m_number_value(speed));
        MObject* t = m_object_new();
        m_object_set(t, m_ptr_value(m_string_new("user", 4)), m_number_value((double)cpus[i].user));
        m_object_set(t, m_ptr_value(m_string_new("nice", 4)), m_number_value((double)cpus[i].nice));
        m_object_set(t, m_ptr_value(m_string_new("sys", 4)), m_number_value((double)cpus[i].sys));
        m_object_set(t, m_ptr_value(m_string_new("idle", 4)), m_number_value((double)cpus[i].idle));
        m_object_set(t, m_ptr_value(m_string_new("irq", 3)), m_number_value((double)cpus[i].irq));
        m_object_set(cpu, m_ptr_value(m_string_new("times", 5)), m_obj_value(t));
        m_array_set(out, out->len, m_obj_value(cpu));
    }
    if (out->len == 0) { /* no /proc/stat — one synthesized core */
        MObject* cpu = m_object_new();
        m_object_set(cpu, m_ptr_value(m_string_new("model", 5)),
                     m_ptr_value(m_string_new(model, (uint32_t)strlen(model))));
        m_object_set(cpu, m_ptr_value(m_string_new("speed", 5)), m_number_value(speed));
        m_object_set(cpu, m_ptr_value(m_string_new("times", 5)), m_obj_value(m_object_new()));
        m_array_set(out, 0, m_obj_value(cpu));
    }
    return m_arr_value(out);
}
#endif
static MValue native_os_network_interfaces(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    MObject* all = m_object_new();
    struct ifaddrs* ifaddr = NULL;
    if (getifaddrs(&ifaddr) != 0)
        return m_obj_value(all); /* node throws; mikro: empty map, not a crash */
    for (struct ifaddrs* ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || !ifa->ifa_netmask) continue;
        int fam = ifa->ifa_addr->sa_family;
        const char* famName = NULL;
        char hostBuf[INET6_ADDRSTRLEN] = "";
        char maskBuf[INET6_ADDRSTRLEN] = "";
        int prefix = -1;
        if (fam == AF_INET) {
            famName = "IPv4";
            struct sockaddr_in* sa = (struct sockaddr_in*)ifa->ifa_addr;
            struct sockaddr_in* nm = (struct sockaddr_in*)ifa->ifa_netmask;
            inet_ntop(AF_INET, &sa->sin_addr, hostBuf, sizeof hostBuf);
            inet_ntop(AF_INET, &nm->sin_addr, maskBuf, sizeof maskBuf);
            uint32_t m = ntohl(nm->sin_addr.s_addr);
            prefix = 0;
            for (int b = 31; b >= 0; b--) if (m & (1u << b)) prefix++;
        } else if (fam == AF_INET6) {
            famName = "IPv6";
            struct sockaddr_in6* sa = (struct sockaddr_in6*)ifa->ifa_addr;
            struct sockaddr_in6* nm = (struct sockaddr_in6*)ifa->ifa_netmask;
            inet_ntop(AF_INET6, &sa->sin6_addr, hostBuf, sizeof hostBuf);
            inet_ntop(AF_INET6, &nm->sin6_addr, maskBuf, sizeof maskBuf);
            prefix = 0;
            for (int b = 0; b < 16; b++) {
                unsigned char c = ((unsigned char*)&nm->sin6_addr)[b];
                for (int bit = 7; bit >= 0; bit--) if (c & (1u << bit)) prefix++;
            }
        } else {
            continue;
        }
        MObject* entry = m_object_new();
        m_object_set(entry, m_ptr_value(m_string_new("address", 7)),
                     m_ptr_value(m_string_new(hostBuf, (uint32_t)strlen(hostBuf))));
        m_object_set(entry, m_ptr_value(m_string_new("netmask", 7)),
                     m_ptr_value(m_string_new(maskBuf, (uint32_t)strlen(maskBuf))));
        m_object_set(entry, m_ptr_value(m_string_new("family", 6)),
                     m_ptr_value(m_string_new(famName, (uint32_t)strlen(famName))));
        {
            char mac[18] = "00:00:00:00:00:00";
#if defined(__linux__)
            /* MAC: /sys/class/net/<name>/address (the AF_PACKET sibling
             * is equally valid; this reads cleaner) */
            char sysPath[256];
            snprintf(sysPath, sizeof sysPath, "/sys/class/net/%s/address", ifa->ifa_name);
            FILE* sf = fopen(sysPath, "r");
            if (sf) {
                if (fgets(mac, sizeof mac, sf)) mac[strcspn(mac, "\n")] = '\0';
                fclose(sf);
            }
#elif defined(__APPLE__)
            /* MAC from the AF_LINK sibling on the same interface name */
            for (struct ifaddrs* s = ifaddr; s; s = s->ifa_next) {
                if (strcmp(s->ifa_name, ifa->ifa_name) != 0) continue;
                if (!s->ifa_addr || s->ifa_addr->sa_family != AF_LINK) continue;
                struct sockaddr_dl* dl = (struct sockaddr_dl*)s->ifa_addr;
                unsigned char* p = (unsigned char*)dl->sdl_data + dl->sdl_nlen;
                if (dl->sdl_alen >= 6) {
                    snprintf(mac, sizeof mac, "%02x:%02x:%02x:%02x:%02x:%02x",
                             p[0], p[1], p[2], p[3], p[4], p[5]);
                }
                break;
            }
#endif
            m_object_set(entry, m_ptr_value(m_string_new("mac", 3)),
                         m_ptr_value(m_string_new(mac, (uint32_t)strlen(mac))));
        }
        int internal = (ifa->ifa_flags & IFF_LOOPBACK) ? 1 : 0;
        m_object_set(entry, m_ptr_value(m_string_new("internal", 8)),
                     internal ? M_TRUE : M_FALSE);
        if (prefix >= 0) {
            char cidr[INET6_ADDRSTRLEN + 5];
            snprintf(cidr, sizeof cidr, "%s/%d", hostBuf, prefix);
            m_object_set(entry, m_ptr_value(m_string_new("cidr", 4)),
                         m_ptr_value(m_string_new(cidr, (uint32_t)strlen(cidr))));
        }
        if (fam == AF_INET6) {
            struct sockaddr_in6* sa6 = (struct sockaddr_in6*)ifa->ifa_addr;
            m_object_set(entry, m_ptr_value(m_string_new("scopeid", 7)),
                         m_number_value((double)sa6->sin6_scope_id));
        }
        /* accumulate under the interface name */
        uint32_t nameLen = (uint32_t)strlen(ifa->ifa_name);
        MValue existing = m_object_get(all, m_ptr_value(m_string_new(ifa->ifa_name, nameLen)));
        if (m_is_arr(existing)) {
            MArray* arr = m_as_arr(existing);
            m_array_set(arr, arr->len, m_obj_value(entry));
        } else {
            MArray* arr = m_array_new();
            m_array_set(arr, 0, m_obj_value(entry));
            m_object_set(all, m_ptr_value(m_string_new(ifa->ifa_name, nameLen)),
                         m_arr_value(arr));
        }
    }
    freeifaddrs(ifaddr);
    return m_obj_value(all);
}
static MValue native_os_loadavg(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv; (void)args; (void)argc;
    double avg[3] = {0, 0, 0};
    if (getloadavg(avg, 3) != 3)
        m_throw_named(vm, "Error", "os.loadavg() failed");
    MArray* a = m_array_new();
    m_array_resize(a, 3);
    a->items[0] = m_number_value(avg[0]);
    a->items[1] = m_number_value(avg[1]);
    a->items[2] = m_number_value(avg[2]);
    return m_arr_value(a);
}
static MValue native_os_uptime(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv; (void)args; (void)argc;
#if defined(__APPLE__)
    struct timeval boottime;
    size_t len = sizeof boottime;
    int mib[2] = {CTL_KERN, KERN_BOOTTIME};
    if (sysctl(mib, 2, &boottime, &len, NULL, 0) != 0)
        m_throw_named(vm, "Error", "os.uptime(): sysctl kern.boottime failed");
    return m_number_value((double)(time(NULL) - boottime.tv_sec));
#else
    FILE* f = fopen("/proc/uptime", "r");
    if (!f) m_throw_named(vm, "Error", "os.uptime(): cannot read /proc/uptime");
    double up = 0;
    if (fscanf(f, "%lf", &up) != 1) { fclose(f); m_throw_named(vm, "Error", "os.uptime(): malformed /proc/uptime"); }
    fclose(f);
    return m_number_value(up);
#endif
}
static MValue native_os_platform(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
#if defined(__APPLE__)
    return m_ptr_value(m_string_new("darwin", 6));
#elif defined(__linux__)
    return m_ptr_value(m_string_new("linux", 5));
#elif defined(_WIN32)
    return m_ptr_value(m_string_new("win32", 5));
#else
    return m_ptr_value(m_string_new("unknown", 7));
#endif
}
static MValue native_os_arch(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
#if defined(__aarch64__) || defined(__arm64__)
    return m_ptr_value(m_string_new("arm64", 5));
#elif defined(__x86_64__) || defined(_M_X64)
    return m_ptr_value(m_string_new("x64", 3));
#elif defined(__i386__) || defined(_M_IX86)
    return m_ptr_value(m_string_new("ia32", 4));
#else
    return m_ptr_value(m_string_new("unknown", 7));
#endif
}
static MValue native_os_totalmem(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv; (void)args; (void)argc;
#if defined(__APPLE__)
    uint64_t mem = 0;
    size_t len = sizeof mem;
    if (sysctlbyname("hw.memsize", &mem, &len, NULL, 0) != 0)
        m_throw_named(vm, "Error", "os.totalmem(): sysctl hw.memsize failed");
    return m_number_value((double)mem);
#else
    long pages = sysconf(_SC_PHYS_PAGES);
    long size = sysconf(_SC_PAGE_SIZE);
    if (pages < 0 || size < 0) m_throw_named(vm, "Error", "os.totalmem(): sysconf failed");
    return m_number_value((double)pages * (double)size);
#endif
}
static MValue native_os_freemem(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv; (void)args; (void)argc;
#if defined(__APPLE__)
    uint64_t freePages = 0, pageSize = 4096;
    size_t len = sizeof freePages;
    if (sysctlbyname("vm.page_free_count", &freePages, &len, NULL, 0) != 0)
        m_throw_named(vm, "Error", "os.freemem(): sysctl vm.page_free_count failed");
    len = sizeof pageSize;
    if (sysctlbyname("hw.pagesize", &pageSize, &len, NULL, 0) != 0) pageSize = 4096;
    return m_number_value((double)freePages * (double)pageSize);
#else
    long pages = sysconf(_SC_AVPHYS_PAGES);
    long size = sysconf(_SC_PAGE_SIZE);
    if (pages < 0 || size < 0) m_throw_named(vm, "Error", "os.freemem(): sysconf failed");
    return m_number_value((double)pages * (double)size);
#endif
}
static MValue native_os_hostname(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    char buf[256];
    if (gethostname(buf, sizeof buf) != 0)
        m_throw_named(vm, "Error", "os.hostname(): gethostname failed");
    buf[sizeof buf - 1] = '\0';
    return m_ptr_value(m_string_new(buf, (uint32_t)strlen(buf)));
}

/* — encode/decodeURIComponent globals — */

/* the URI argument is ToString'd through the spec protocol (hint
 * string, full side effects, the Symbol poison throws) — the flat
 * m_value_string is not it (it stringifies objects to "[object X]"
 * without consulting toString/valueOf) */
static MString* uri_arg_string(VM* vm, MValue v) {
    return m_as_string(m_vm_to_string(vm, v));
}

/* EncodeUTF8's law: a lone surrogate cannot enter the URI byte world
 * (URIError, not %ED%A0%80). Returns with s validated or throws */
static void uri_check_surrogates(VM* vm, MString* s) {
    for (uint32_t i = 0; i < s->len; i++) {
        if (s->units[i] >= 0xD800 && s->units[i] <= 0xDFFF) {
            if (s->units[i] <= 0xDBFF && i + 1 < s->len &&
                s->units[i + 1] >= 0xDC00 && s->units[i + 1] <= 0xDFFF) {
                i++; /* a valid astral pair */
                continue;
            }
            m_throw_named(vm, "URIError", "URI malformed");
        }
    }
}

static int uri_reserved(uint8_t c); /* defined below (decodeURI block) */

/* — the unit-based decoder core (shared by decodeURI and
 * decodeURIComponent): the raw (non-%) code units pass through verbatim
 * at the code-unit level — a lone surrogate in the input is legal URI
 * text and decodes to itself (spec: only the percent-encoded bytes are
 * validated as UTF-8). Returns the decoded string, or null on a
 * malformed %XX sequence (the caller throws URIError). */
static MString* uri_decode_units(MString* s, int keep_reserved) {
    uint32_t cap = s->len * 2 + 4;
    uint16_t* out = (uint16_t*)malloc((size_t)cap * sizeof(uint16_t));
    if (!out) m_fatal("out of memory");
    uint32_t o = 0;
    uint32_t i = 0;
    uint8_t seq[4];
    uint32_t seqn = 0;
    while (i < s->len) {
        uint16_t u = s->units[i];
        if (u == '%') {
            if (i + 2 >= s->len) goto malformed;
            uint16_t h1 = s->units[i + 1], h2 = s->units[i + 2];
            if (h1 > 0x7F || h2 > 0x7F) goto malformed; /* hex is ASCII */
            int hi = hex_val((int)h1), lo = hex_val((int)h2);
            if (hi < 0 || lo < 0) goto malformed;
            uint8_t b = (uint8_t)((hi << 4) | lo);
            if (seqn == 0 && keep_reserved && uri_reserved(b)) {
                /* a reserved byte stays percent-encoded, verbatim (spec) */
                out[o++] = '%';
                out[o++] = h1;
                out[o++] = h2;
                i += 3;
                continue;
            }
            seq[seqn++] = b;
            uint32_t need = 0;
            if (seq[0] < 0x80) need = 1;
            else if ((seq[0] & 0xE0u) == 0xC0u) need = 2;
            else if ((seq[0] & 0xF0u) == 0xE0u) need = 3;
            else if ((seq[0] & 0xF8u) == 0xF0u) need = 4;
            if (need == 0) goto malformed; /* stray continuation start */
            if (seqn == need) {
                /* validate and decode this one UTF-8 sequence */
                uint32_t cp;
                if (need == 1) cp = seq[0];
                else if (need == 2) cp = seq[0] & 0x1Fu;
                else if (need == 3) cp = seq[0] & 0x0Fu;
                else cp = seq[0] & 0x07u;
                for (uint32_t k = 1; k < need; k++) {
                    if ((seq[k] & 0xC0u) != 0x80u) goto malformed;
                    cp = (cp << 6) | (uint32_t)(seq[k] & 0x3Fu);
                }
                if ((need == 2 && cp < 0x80) ||
                    (need == 3 && cp < 0x800) ||
                    (need == 4 && cp < 0x10000)) goto malformed; /* overlong */
                if (cp >= 0xD800 && cp <= 0xDFFF) goto malformed;
                if (cp > 0x10FFFF) goto malformed;
                if (cp < 0x10000) {
                    out[o++] = (uint16_t)cp;
                } else {
                    uint32_t v = cp - 0x10000;
                    out[o++] = (uint16_t)(0xD800 + (v >> 10));
                    out[o++] = (uint16_t)(0xDC00 + (v & 0x3FF));
                }
                seqn = 0;
            }
            i += 3;
            continue;
        }
        if (seqn) goto malformed; /* a raw unit where a continuation was due */
        out[o++] = u; /* verbatim: astral pairs copy as their two units */
        i++;
    }
    if (seqn) goto malformed; /* truncated escape at end of input */
    {
        MString* r = m_string_units(out, o);
        free(out);
        return r;
    }
malformed:
    free(out);
    return NULL;
}

static int uri_unreserved(uint8_t c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
           c == '!' || c == '~' || c == '*' || c == '\'' || c == '(' || c == ')';
}
static MValue native_encode_uri_component(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 1) m_throw_named(vm, "TypeError", "encodeURIComponent: expected a string");
    MString* s = uri_arg_string(vm, args[0]);
    uri_check_surrogates(vm, s);
    uint32_t wl32 = 0;
    char* wire = m_string_utf8(s, &wl32);
    size_t wl = (size_t)wl32;
    char* out = malloc(wl * 3 + 1);
    if (!out) { free(wire); m_fatal("out of memory"); }
    size_t o = 0;
    for (size_t i = 0; i < wl; i++) {
        uint8_t c = (uint8_t)wire[i];
        if (uri_unreserved(c)) out[o++] = (char)c;
        else o += (size_t)snprintf(out + o, 4, "%%%02X", c);
    }
    out[o] = '\0'; /* m_string_ascii strlen()s: the buffer's malloc room
        for snprintf NULs is not a terminator (heap-overflow read) */
    MValue r = m_ptr_value(m_string_ascii(out)); /* percent output is ASCII */
    free(out);
    free(wire);
    return r;
}
static MValue native_decode_uri_component(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 1) m_throw_named(vm, "TypeError", "decodeURIComponent: expected a string");
    MString* s = uri_arg_string(vm, args[0]);
    MString* r = uri_decode_units(s, 0);
    if (!r) m_throw_named(vm, "URIError", "URI malformed");
    return m_ptr_value(r);
}

/* — registry tables — */
static const MNativeEntry kUrlCtorNatives[] = {
    {"URL", native_url_ctor},
};
/* URL.prototype.toJSON — spec returns this.href (the serialized URL).
 * Foreign receivers throw node's exact TypeError; a URL without an href
 * (mikro internals never mint one) answers "". */
static MValue native_url_to_json(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc; (void)vm;
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError",
                      "Method URL.prototype.toJSON called on incompatible receiver");
    MObject* o = m_as_obj(thisv);
    MValue v = m_object_get(o, m_ptr_value(m_string_new("href", 4)));
    if (m_is_string(v)) return v;
    return m_ptr_value(m_string_new("", 0));
}

static const MNativeEntry kUrlMethodsNatives[] = {
    {"toString", native_url_toString},
    {"toJSON", native_url_to_json},
};
static const MNativeEntry kUrlSearchParamsCtorNatives[] = {
    {"URLSearchParams", native_urlsearchparams_ctor},
};
static const MNativeEntry kUrlSearchParamsMethodsNatives[] = {
    {"get", native_usp_get},
    {"set", native_usp_set},
    {"has", native_usp_has},
    {"delete", native_usp_delete},
    {"append", native_usp_append},
    {"forEach", native_usp_forEach},
    {"toString", native_usp_toString},
};
static const MNativeEntry kUrlModuleNatives[] = {
    {"fileURLToPath", native_file_url_to_path},
    {"pathToFileURL", native_path_to_file_url},
};
static const MNativeEntry kOsNatives[] = {
    {"loadavg", native_os_loadavg},
    {"uptime", native_os_uptime},
    {"platform", native_os_platform},
    {"arch", native_os_arch},
    {"totalmem", native_os_totalmem},
    {"freemem", native_os_freemem},
    {"hostname", native_os_hostname},
    {"tmpdir", native_os_tmpdir},
    {"homedir", native_os_homedir},
    {"cpus", native_os_cpus},
    {"networkInterfaces", native_os_network_interfaces},
    {"availableParallelism", native_os_available_parallelism},
    {"endianness", native_os_endianness},
    {"type", native_os_type},
    {"release", native_os_release},
    {"version", native_os_version},
    {"machine", native_os_machine},
    {"userInfo", native_os_user_info},
};
/* — encodeURI / decodeURI: the unreserved+reserved variant — the escape
 * set leaves uriReserved (";/?:@&=+$,#") literal; decodeURI keeps
 * escapes that would decode to a reserved byte (spec) — */
static int uri_reserved(uint8_t c) {
    return c == ';' || c == '/' || c == '?' || c == ':' || c == '@' ||
           c == '&' || c == '=' || c == '+' || c == '$' || c == ',' ||
           c == '#';
}
static MValue native_encode_uri(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 1) m_throw_named(vm, "TypeError", "encodeURI: expected a string");
    MString* s = uri_arg_string(vm, args[0]);
    uri_check_surrogates(vm, s);
    uint32_t wl32 = 0;
    char* wire = m_string_utf8(s, &wl32);
    size_t wl = (size_t)wl32;
    char* out = malloc(wl * 3 + 1);
    if (!out) { free(wire); m_fatal("out of memory"); }
    size_t o = 0;
    for (size_t i = 0; i < wl; i++) {
        uint8_t c = (uint8_t)wire[i];
        if (uri_unreserved(c) || uri_reserved(c)) out[o++] = (char)c;
        else o += (size_t)snprintf(out + o, 4, "%%%02X", c);
    }
    out[o] = '\0'; /* m_string_ascii strlen()s: the buffer's malloc room
        for snprintf NULs is not a terminator (heap-overflow read) */
    MValue r = m_ptr_value(m_string_ascii(out));
    free(out);
    free(wire);
    return r;
}
static MValue native_decode_uri(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 1) m_throw_named(vm, "TypeError", "decodeURI: expected a string");
    MString* s = uri_arg_string(vm, args[0]);
    MString* r = uri_decode_units(s, 1);
    if (!r) m_throw_named(vm, "URIError", "URI malformed");
    return m_ptr_value(r);
}

static const MNativeEntry kEncodeUriNatives[] = {
    {"encodeURI", native_encode_uri},
};
static const MNativeEntry kDecodeUriNatives[] = {
    {"decodeURI", native_decode_uri},
};
const MNativeEntry* m_encode_uri_natives(uint32_t* count) {
    *count = sizeof kEncodeUriNatives / sizeof kEncodeUriNatives[0];
    return kEncodeUriNatives;
}
const MNativeEntry* m_decode_uri_natives(uint32_t* count) {
    *count = sizeof kDecodeUriNatives / sizeof kDecodeUriNatives[0];
    return kDecodeUriNatives;
}

static const MNativeEntry kEncodeUriCNatives[] = {
    {"encodeURIComponent", native_encode_uri_component},
};
static const MNativeEntry kDecodeUriCNatives[] = {
    {"decodeURIComponent", native_decode_uri_component},
};

const MNativeEntry* m_url_ctor_natives(uint32_t* count) {
    *count = sizeof kUrlCtorNatives / sizeof kUrlCtorNatives[0];
    return kUrlCtorNatives;
}
const MNativeEntry* m_url_methods_natives(uint32_t* count) {
    *count = sizeof kUrlMethodsNatives / sizeof kUrlMethodsNatives[0];
    return kUrlMethodsNatives;
}
const MNativeEntry* m_urlsearchparams_ctor_natives(uint32_t* count) {
    *count = sizeof kUrlSearchParamsCtorNatives / sizeof kUrlSearchParamsCtorNatives[0];
    return kUrlSearchParamsCtorNatives;
}
const MNativeEntry* m_urlsearchparams_methods_natives(uint32_t* count) {
    *count = sizeof kUrlSearchParamsMethodsNatives / sizeof kUrlSearchParamsMethodsNatives[0];
    return kUrlSearchParamsMethodsNatives;
}
const MNativeEntry* m_url_module_natives(uint32_t* count) {
    *count = sizeof kUrlModuleNatives / sizeof kUrlModuleNatives[0];
    return kUrlModuleNatives;
}
const MNativeEntry* m_os_natives(uint32_t* count) {
    *count = sizeof kOsNatives / sizeof kOsNatives[0];
    return kOsNatives;
}
const MNativeEntry* m_encode_uri_c_natives(uint32_t* count) {
    *count = sizeof kEncodeUriCNatives / sizeof kEncodeUriCNatives[0];
    return kEncodeUriCNatives;
}
const MNativeEntry* m_decode_uri_c_natives(uint32_t* count) {
    *count = sizeof kDecodeUriCNatives / sizeof kDecodeUriCNatives[0];
    return kDecodeUriCNatives;
}
