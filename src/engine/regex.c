/*
 * The RegExp engine (deviation #14) — see regex.h for the supported subset.
 *
 * Design: a recursive backtracking matcher over a flat AST. Every node
 * carries a `next` pointer threading its enclosing sequence; groups are
 * RE_GROUP_START/RE_GROUP_END markers so capture ranges close on the
 * match path, not the parse path. Backtracking restores capture state from
 * explicit snapshots pushed on the call stack (patterns are tiny).
 *
 * Leftmost match, alternation preferred in source order, quantifiers
 * greedy — the JavaScript order of preference for this subset.
 */
#include "regex.h"
#include "unicode_tables.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define RE_FAIL ((size_t)-1)
#define RE_MAX_REPS 4096
#define RE_MAX_REPEAT 4096 /* explicit {n,m} bounds clamp to this */
#define RE_INF 0xFFFFFFFFu /* * + and {n,} — unbounded (stateless reps
                                  run iteratively on the heap; stateful
                                  reps clamp to RE_MAX_REPEAT in rep_k) */
#define RE_MAX_GROUPS 64
#define RE_MAX_PATTERN 4096

typedef enum {
    N_END = 0,     /* end of the instruction chain */
    N_LITERAL,
    N_DOT,
    N_CLASS,
    N_ANCHOR_S,
    N_ANCHOR_E,
    N_BOUNDARY,
    N_NOT_BOUNDARY,
    N_GROUP_START,
    N_GROUP_END,
    N_ALT,
    N_REPEAT,
    N_LOOK,        /*  zero-width lookahead; min = negate flag */
    N_BACKREF,      /*  byte = the group index; lazy = forward ref */
    N_EMPTY,         /*  the empty branch of an optional-group
                     * rewrite — matches, consumes nothing */
    N_PROP           /*  \p{...}/\P{...} — byte = propId,
                      * negated = \P form */
} ReKind;

typedef struct ReNode {
    ReKind kind;
    struct ReNode* next;
    unsigned char byte;     /* N_LITERAL */
    unsigned char blen;     /* N_LITERAL: the UTF-8 sequence length
                             * (1..6 — a whole pattern character; repeats
                             * and anchors apply per character, per V8
                             * non-unicode truth; 6 = the wtf-8 lead/trail
                             * pair join does under u) */
    unsigned char seq[6];   /* N_LITERAL: the sequence bytes (blen=1: seq[0]) */
    struct ReNode* body;    /* N_GROUP_START/N_REPEAT body; N_ALT: first branch */
    struct ReNode* other;   /* N_ALT: remaining alternatives */
    int groupOf;            /* N_GROUP_START/end: capture index (>=1), 0 none */
    int min, max;           /* N_REPEAT (max == RE_MAX_REPEAT for infinity) */
    uint8_t lazy;           /* N_REPEAT: prefer fewest reps (backtrack forward) */
    uint32_t bits[8];       /* N_CLASS: 256-bit membership set */
    int negated;            /* N_CLASS / N_PROP: author-level negation */
    uint32_t cp;            /* N_LITERAL (u mode): the decoded code
                             * point — folded at parse time under /iu */
    uint32_t* cpRanges;     /* N_CLASS (u mode): sorted first,last pairs
                             * (heap-owned, freed via MRe->owned) */
    uint32_t cpRangeCount;  /* N_CLASS (u mode): number of pairs         */
} ReNode;

struct MRe {
    ReNode* root;           /* the instruction chain (ends in N_END) */
    ReNode** arena;         /* owns the nodes (stable pointers) */
    uint32_t arenaCount;    /* number of nodes in arena */
    uint32_t ngroups;        /* capturing groups, excluding group 0 */
    int ignoreCase;
    int multiline;           /*  per-line anchors */
    int dotAll;              /*  dot spans the terminators */
    int unicode;            /*  code-point atom truth */
    void** owned;            /*  heap tables (class range lists) */
    uint32_t ownedCount, ownedCap;
};

typedef struct {
    const char* s;
    size_t len, pos;
    const char* err;
    size_t errAt;
    int inClass;
    int ignoreCase;
    int unicode;            /*   */
    uint32_t ngroups;
    ReNode** arena;         /* array of node pointers; nodes never move */
    uint32_t arenaCount, arenaCap;
    void** owned;            /* heap tables tracked for MRe handoff */
    uint32_t ownedCount, ownedCap;
} ReParser;

static void arena_free(ReParser* p) {
    for (uint32_t i = 0; i < p->arenaCount; i++) free(p->arena[i]);
    free(p->arena);
    p->arena = NULL;
    p->arenaCount = 0;
}

/* — heap-table ownership (u-mode class range lists) — */

static int own_add(ReParser* p, void* ptr) {
    if (p->ownedCount == p->ownedCap) {
        uint32_t cap = p->ownedCap ? p->ownedCap * 2 : 16;
        void** na = realloc(p->owned, sizeof(void*) * cap);
        if (!na) { free(ptr); p->err = "out of memory"; p->errAt = p->pos; return -1; }
        p->owned = na;
        p->ownedCap = cap;
    }
    p->owned[p->ownedCount++] = ptr;
    return 0;
}

static void owned_free(ReParser* p) {
    for (uint32_t i = 0; i < p->ownedCount; i++) free(p->owned[i]);
    free(p->owned);
    p->owned = NULL;
    p->ownedCount = 0;
    p->ownedCap = 0;
}

/* — the generated-table access layer (unicode_tables.h) — */

/* Unicode C/S simple case folding under /iu — the spec's "the file
 * CaseFolding.txt … provides a simple or common case folding mapping";
 * exact-match binary search over the generated table. */
static uint32_t rx_fold(uint32_t cp) {
    size_t lo = 0, hi = RX_FOLD_COUNT;
    while (lo < hi) {
        size_t mid = (lo + hi) >> 1;
        uint32_t f = rx_fold_tab[mid].from;
        if (f == cp) return rx_fold_tab[mid].to;
        if (f < cp) lo = mid + 1;
        else hi = mid;
    }
    return cp;
}

/* property membership over the generated ranges pool */
static int rx_prop_contains(uint32_t prop, uint32_t cp) {
    RxPropSpan sp = rx_prop_tab[prop];
    size_t lo = 0, hi = sp.count;
    while (lo < hi) {
        size_t mid = (lo + hi) >> 1;
        RxRange r = rx_ranges_pool[sp.offset + mid];
        if (cp < r.first) hi = mid;
        else if (cp > r.last) lo = mid + 1;
        else return 1;
    }
    return 0;
}

/* faces outside the regex tier (toLowerCase's Final_Sigma) need the
 * Cased / Case_Ignorable binary tables; the enum values live in the
 * generated header, which the faces don't include */
int m_unicode_is_cased(uint32_t cp) { return rx_prop_contains(RX_PROP_BIN_Cased, cp); }
int m_unicode_is_case_ignorable(uint32_t cp) { return rx_prop_contains(RX_PROP_BIN_Case_Ignorable, cp); }

/* exact-match alias lookup (node implements no loose matching) */
static int rx_alias_lookup(const char* name, size_t len, uint16_t* out) {
    char buf[64];
    if (len >= sizeof buf) return 0;
    memcpy(buf, name, len);
    buf[len] = 0;
    uint16_t lo = 0, hi = RX_ALIAS_COUNT;
    while (lo < hi) {
        uint16_t mid = (uint16_t)((lo + hi) >> 1);
        int c = strcmp(buf, rx_aliases[mid].name);
        if (c == 0) { *out = rx_aliases[mid].prop; return 1; }
        if (c < 0) hi = mid;
        else lo = mid + 1;
    }
    return 0;
}

/* decode the code point at pos (wire-valid subject or pattern);
 * returns the mask length in bytes and the cp via *out */
static uint32_t rx_cp_at(const char* s, size_t len, size_t pos,
                         size_t* width) {
    unsigned char b = (unsigned char)s[pos];
    uint32_t cp;
    if (b < 0x80) { cp = b; *width = 1; return cp; }
    if (b >= 0xC2 && b <= 0xDF && pos + 1 < len) {
        cp = ((uint32_t)(b & 0x1F) << 6) | (s[pos + 1] & 0x3F);
        *width = 2; return cp;
    }
    if (b >= 0xE0 && b <= 0xEF && pos + 2 < len) {
        /* (the wtf-8 wire): a well-formed lead/trail pair at
         * this position is one code point — the wire keeps surrogate
         * units as their own 3-byte sequences, so pairs re-join here */
        if (b == 0xED && pos + 5 < len) {
            unsigned char b1 = (unsigned char)s[pos + 1];
            unsigned char b2 = (unsigned char)s[pos + 2];
            unsigned char b3 = (unsigned char)s[pos + 3];
            unsigned char b4 = (unsigned char)s[pos + 4];
            unsigned char b5 = (unsigned char)s[pos + 5];
            if (b3 == 0xED && b1 >= 0xA0 && b1 <= 0xBB && b2 >= 0x80 && b2 <= 0xBF &&
                b4 >= 0xB0 && b4 <= 0xBF && b5 >= 0x80 && b5 <= 0xBF) {
                uint32_t hi = (((uint32_t)(b & 0x0F) << 12) | ((uint32_t)(b1 & 0x3F) << 6) |
                               (uint32_t)(b2 & 0x3F)) - 0xD800u;
                uint32_t lo = (((uint32_t)(b3 & 0x0F) << 12) | ((uint32_t)(b4 & 0x3F) << 6) |
                               (uint32_t)(b5 & 0x3F)) - 0xDC00u;
                cp = 0x10000u + (hi << 10) + lo;
                *width = 6; return cp;
            }
        }
        cp = ((uint32_t)(b & 0x0F) << 12) | ((uint32_t)(s[pos + 1] & 0x3F) << 6) |
             (s[pos + 2] & 0x3F);
        *width = 3; return cp;
    }
    if (b >= 0xF0 && b <= 0xF4 && pos + 3 < len) {
        cp = ((uint32_t)(b & 0x07) << 18) | ((uint32_t)(s[pos + 1] & 0x3F) << 12) |
             ((uint32_t)(s[pos + 2] & 0x3F) << 6) | (s[pos + 3] & 0x3F);
        *width = 4; return cp;
    }
    /* unreachable on validated input; treat as U+FFFD, one byte wide */
    *width = 1;
    return 0xFFFD;
}

/* — u-mode classes as sorted code-point range lists — */

typedef struct RxClass RxClass;
struct RxClass {
    uint32_t* data;      /* first,last pairs, sorted, disjoint */
    uint32_t count, cap;
};

static int rc_reserve(RxClass* rc, uint32_t need) {
    if (rc->count + need <= rc->cap) return 0;
    uint32_t cap = rc->cap ? rc->cap : 16;
    while (cap < rc->count + need) cap *= 2;
    uint32_t* na = realloc(rc->data, sizeof(uint32_t) * 2 * cap);
    if (!na) return -1;
    rc->data = na;
    rc->cap = cap;
    return 0;
}

static void rc_free(RxClass* rc) {
    free(rc->data);
    rc->data = NULL;
    rc->count = rc->cap = 0;
}

/* insert [first,last], merging overlapping/adjacent ranges */
static int rc_add_range(RxClass* rc, uint32_t first, uint32_t last) {
    if (first > last) return 0;
    uint32_t lo = 0, hi = rc->count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) >> 1;
        if (rc->data[2*mid+1] + 1 < first) lo = mid + 1;
        else hi = mid;
    }
    uint32_t i = lo, end = lo;
    uint32_t nf = first, nl = last;
    while (end < rc->count && rc->data[2*end] <= nl + 1) {
        if (rc->data[2*end] < nf) nf = rc->data[2*end];
        if (rc->data[2*end+1] > nl) nl = rc->data[2*end+1];
        end++;
    }
    uint32_t removed = end - i;
    if (rc_reserve(rc, 1)) return -1;
    memmove(rc->data + 2*(i+1), rc->data + 2*end,
            (size_t)(rc->count - end) * 2 * sizeof(uint32_t));
    rc->data[2*i] = nf;
    rc->data[2*i+1] = nl;
    rc->count = rc->count - removed + 1;
    return 0;
}

/* union the whole range set of a property into the class */
static int rc_add_prop(RxClass* rc, uint16_t prop, int negated) {
    RxPropSpan sp = rx_prop_tab[prop];
    if (!negated) {
        for (uint32_t i = 0; i < sp.count; i++) {
            RxRange r = rx_ranges_pool[sp.offset + i];
            if (rc_add_range(rc, r.first, r.last)) return -1;
        }
        return 0;
    }
    /* the complement over [0, 0x10FFFF] */
    uint32_t next = 0;
    for (uint32_t i = 0; i < sp.count; i++) {
        RxRange r = rx_ranges_pool[sp.offset + i];
        if (r.first > next)
            if (rc_add_range(rc, next, r.first - 1)) return -1;
        next = r.last + 1;
    }
    if (next <= 0x10FFFF)
        if (rc_add_range(rc, next, 0x10FFFF)) return -1;
    return 0;
}

/* caseless: union Canonicalize(cp) of every member until fixpoint */
static int rc_fold_close(RxClass* rc) {
    for (;;) {
        uint32_t count = rc->count;
        uint32_t* snap = malloc((size_t)count * 2 * sizeof(uint32_t));
        if (!snap) return -1;
        memcpy(snap, rc->data, (size_t)count * 2 * sizeof(uint32_t));
        for (uint32_t i = 0; i < count; i++) {
            for (uint32_t cp = snap[2*i]; cp <= snap[2*i+1]; cp++) {
                uint32_t f = rx_fold(cp);
                if (f != cp) {
                    if (rc_add_range(rc, f, f)) { free(snap); return -1; }
                }
            }
        }
        free(snap);
        if (rc->count == count) return 0;
    }
}

/* complement over [0, 0x10FFFF] */
static int rc_invert(RxClass* rc) {
    RxClass out = {0};
    uint32_t next = 0;
    for (uint32_t i = 0; i < rc->count; i++) {
        uint32_t a = rc->data[2*i], b = rc->data[2*i+1];
        if (a > next && rc_add_range(&out, next, a - 1)) { rc_free(&out); return -1; }
        next = b + 1;
    }
    if (next <= 0x10FFFF && rc_add_range(&out, next, 0x10FFFF)) { rc_free(&out); return -1; }
    rc_free(rc);
    *rc = out;
    return 0;
}



/* — bit helpers — */

static void bit_set(uint32_t bits[8], unsigned char b) { bits[b >> 5] |= (1u << (b & 31)); }
static int bit_test(const uint32_t bits[8], unsigned char b) { return (bits[b >> 5] >> (b & 31)) & 1u; }
static int bits_any(const uint32_t bits[8]) { for (int i = 0; i < 8; i++) if (bits[i]) return 1; return 0; }

static void class_add_range(uint32_t bits[8], unsigned lo, unsigned hi, int icase) {
    for (unsigned b = lo; b <= hi; b++) {
        bit_set(bits, (unsigned char)b);
        if (icase) {
            unsigned other = (b >= 'a' && b <= 'z') ? b - 32 :
                             (b >= 'A' && b <= 'Z') ? b + 32 : 0;
            if (other) bit_set(bits, (unsigned char)other);
        }
    }
}

/* builtin class bitmaps: \d \w \s (their negations via the negated flag) */
static const uint32_t kDigit[8] = {0x00000000u, 0x03FF0000u, 0, 0, 0, 0, 0, 0}; /* 0-9 in word 1 */

static void builtin_class(uint32_t bits[8], char which, int ignoreCase) {
    (void)ignoreCase;
    memset(bits, 0, sizeof(uint32_t) * 8);
    switch (which) {
        case 'd': memcpy(bits, kDigit, sizeof kDigit); break;
        case 'w': {
            /* [0-9A-Za-z_] */
            for (unsigned b = '0'; b <= '9'; b++) bit_set(bits, (unsigned char)b);
            for (unsigned b = 'A'; b <= 'Z'; b++) bit_set(bits, (unsigned char)b);
            for (unsigned b = 'a'; b <= 'z'; b++) bit_set(bits, (unsigned char)b);
            bit_set(bits, '_');
            break;
        }
        case 's':
            for (const char* ws = " \t\r\n\v\f"; *ws; ws++)
                bit_set(bits, (unsigned char)*ws);
            break;
    }
}

static int is_word_byte(unsigned char b) {
    return (b >= '0' && b <= '9') || (b >= 'A' && b <= 'Z') ||
           (b >= 'a' && b <= 'z') || b == '_';
}

/* — arena — */

static ReNode* node_new(ReParser* p) {
    if (p->arenaCount == p->arenaCap) {
        p->arenaCap = p->arenaCap ? p->arenaCap * 2 : 32;
        ReNode** na = realloc(p->arena, sizeof(ReNode*) * p->arenaCap);
        if (!na) { p->err = "out of memory"; p->errAt = p->pos; return NULL; }
        p->arena = na;
    }
    ReNode* n = calloc(1, sizeof *n);
    if (!n) { p->err = "out of memory"; p->errAt = p->pos; return NULL; }
    p->arena[p->arenaCount++] = n;
    return n;
}

static void parser_fail(ReParser* p, const char* msg, size_t at) {
    if (!p->err) { p->err = msg; p->errAt = at; }
}

static void free_forest(ReNode* n) {
    (void)n; /* arena teardown happens with the parser/program */
}

/* — parser — */

static ReNode* parse_alt(ReParser* p);

static int peek(ReParser* p) {
    return p->pos < p->len ? (unsigned char)p->s[p->pos] : -1;
}

static int accept(ReParser* p, char c) {
    if (peek(p) == (unsigned char)c) { p->pos++; return 1; }
    return 0;
}


static int hex_digit(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int utf8_encode_cp(uint32_t cp, unsigned char* out);
static int builtin_ranges(char which, int negated, RxClass* rc);

/* parse a \-escape as a single-byte literal or builtin class node */
static ReNode* parse_escape(ReParser* p, size_t escPos) {
    int c = peek(p);
    if (c < 0) { parser_fail(p, "dangling '\\' at end of pattern", escPos); return NULL; }
    p->pos++;
    ReNode* n = node_new(p);
    if (!n) return NULL;
    switch (c) {
        case 'd': case 'D': case 'w': case 'W': case 's': case 'S': {
            n->kind = N_CLASS;
            char which = (char)(c | 32); /* fold case */
            n->negated = (c >= 'A' && c <= 'Z'); /* \D \W \S are uppercase */
            if (p->unicode || (c | 32) == 's') {
                /* (u) + (non-u): \s is the White_Space
                 * property minus U+0085 plus U+FEFF — not byte-
                 * expressible, so always bake the generated ranges */
                RxClass rc;
                memset(&rc, 0, sizeof rc);
                if (builtin_ranges(which, n->negated, &rc)) {
                    parser_fail(p, "out of memory", escPos);
                    rc_free(&rc);
                    return NULL;
                }
                n->cpRanges = rc.data;
                n->cpRangeCount = rc.count;
                n->negated = 0;
                if (n->cpRanges && own_add(p, n->cpRanges)) {
                    parser_fail(p, "out of memory", escPos);
                    return NULL;
                }
                return n;
            }
            builtin_class(n->bits, which, p->ignoreCase);
            return n;
        }
        case 'n': n->kind = N_LITERAL; n->byte = '\n'; n->cp = '\n'; return n;
        case 'r': n->kind = N_LITERAL; n->byte = '\r'; n->cp = '\r'; return n;
        case 't': n->kind = N_LITERAL; n->byte = '\t'; n->cp = '\t'; return n;
        case '0':
            /* \0: the NUL. Bare is fine everywhere; a following digit
             * is the Annex-B octal family — refused loudly under u
             * (bh.1.4 early error, unicode_restricted_octal_escape). */
            if (p->unicode && peek(p) >= '0' && peek(p) <= '9') {
                parser_fail(p, "octal escape is not in the Mikro "
                               "profile's unicode grammar", escPos);
                return NULL;
            }
            n->kind = N_LITERAL; n->byte = 0; n->blen = 1; n->seq[0] = 0;
            n->cp = 0; return n;
        case 'f': n->kind = N_LITERAL; n->byte = '\f'; n->cp = '\f'; return n;
        case 'v': n->kind = N_LITERAL; n->byte = '\v'; n->cp = '\v'; return n;
        case 'c': {
            /* \cX — the control escape. Both modes (the u grammar
             * carries it too): an ASCII letter maps to its control
             * code (& 0x1F, case-insensitive). Non-u Annex-B
             * non-letter forms (the lenient "\c1" literal re-parse)
             * stay a loud refusal — mikro never silently re-patterns;
             * u-mode non-letters are an early error, per spec. */
            int cc = peek(p);
            if ((cc >= 'A' && cc <= 'Z') || (cc >= 'a' && cc <= 'z')) {
                p->pos++;
                uint32_t v = (uint32_t)(cc & 0x1F);
                n->kind = N_LITERAL;
                n->byte = (unsigned char)v;
                n->cp = v;
                return n;
            }
            parser_fail(p, p->unicode
                                 ? "invalid identity escape in unicode pattern"
                                 : "unsupported escape sequence",
                        escPos);
            return NULL;
        }
        case 'x': {
            int hi = peek(p);
            if (hi < 0) { parser_fail(p, "dangling '\\x' escape", escPos); return NULL; }
            p->pos++;
            int lo = peek(p);
            if (lo < 0) { parser_fail(p, "truncated '\\x' escape", escPos); return NULL; }
            p->pos++;
            int hiVal = hex_digit(hi), loVal = hex_digit(lo);
            if (hiVal < 0 || loVal < 0) {
                parser_fail(p, "invalid hex escape '\\x'", escPos);
                return NULL;
            }
            {
                unsigned cp = (unsigned)((hiVal << 4) | loVal);
                n->kind = N_LITERAL;
                n->byte = (unsigned char)cp;
                n->cp = cp;
                if (cp < 0x80) {
                    return n;
                }
                /* the wire is UTF-8: a high hex escape is the two-byte
                 * sequence of U+0080..U+00FF — node's \xFF matches
                 * "ÿ" */
                unsigned char enc[4];
                n->blen = (unsigned char)utf8_encode_cp(cp, enc);
                memcpy(n->seq, enc, n->blen);
                n->byte = n->seq[0];
                return n;
            }
        }
        case 'u': {
            /* (the unicode tier): \u{...} code-point escape —
             * unicode-flag only, 1..∞ hex digits, value ≤ 0x10FFFF.
             * The bare \uXXXX form everywhere. Under u, a lead
             * surrogate immediately followed by a \uTRAIL escape
             * encodes one code point (spec RegExpUnicodeEscapeSequence
             * LeadSurrogate \u TrailSurrogate). */
            if (peek(p) == '{') {
                if (!p->unicode) {
                    parser_fail(p,
                        "the \\u{...} code-point escape rides the "
                        "unicode-flag tier (not in the Mikro profile)",
                        escPos);
                    return NULL;
                }
                p->pos++; /* '{' */
                unsigned cpU = 0;
                int digits = 0;
                for (;;) {
                    int h = peek(p);
                    if (h == '}') { p->pos++; break; }
                    int hv = hex_digit(h);
                    if (h < 0 || hv < 0) {
                        parser_fail(p, "invalid hex escape '\\u{'", escPos);
                        return NULL;
                    }
                    p->pos++;
                    digits++;
                    if (cpU > 0x10FFFF) continue; /* keep consuming, still error */
                    cpU = cpU * 16u + (unsigned)hv;
                }
                if (digits == 0) {
                    parser_fail(p, "empty \\u{...} escape", escPos);
                    return NULL;
                }
                if (cpU > 0x10FFFF) {
                    parser_fail(p, "invalid Unicode escape", escPos);
                    return NULL;
                }
                n->kind = N_LITERAL;
                n->cp = cpU;
                if (cpU < 0x80) {
                    n->blen = 1; n->seq[0] = (unsigned char)cpU; n->byte = (unsigned char)cpU;
                } else {
                    unsigned char enc[4];
                    n->blen = (unsigned char)utf8_encode_cp(cpU, enc);
                    memcpy(n->seq, enc, n->blen);
                    n->byte = n->seq[0];
                }
                return n;
            }
            unsigned cp = 0;
            for (int k = 0; k < 4; k++) {
                int h = peek(p);
                if (h < 0) {
                    parser_fail(p, "dangling '\\u' escape", escPos);
                    return NULL;
                }
                p->pos++;
                int hv = hex_digit(h);
                if (hv < 0) {
                    parser_fail(p, "invalid hex escape '\\u'", escPos);
                    return NULL;
                }
                cp = cp * 16u + (unsigned)hv;
            }
            /* the u-mode surrogate-pair join — a lead half
             * followed at the very next position by a \uTRAIL half is
             * one code point (spec RegExpUnicodeEscapeSequence). The
             * trail is consumed only when well-formed; a lone lead
             * stands alone (it matches a lone surrogate unit). */
            if (p->unicode && cp >= 0xD800 && cp <= 0xDBFF &&
                p->pos + 6 <= p->len &&
                p->s[p->pos] == '\\' && p->s[p->pos + 1] == 'u') {
                size_t save = p->pos;
                p->pos += 2;
                size_t trailBase = p->pos;
                unsigned lo16 = 0;
                int ok = 1;
                for (int k = 0; k < 4; k++) {
                    int hv = hex_digit((unsigned char)p->s[trailBase + (size_t)k]);
                    if (hv < 0) { ok = 0; break; }
                    lo16 = lo16 * 16u + (unsigned)hv;
                }
                if (ok) p->pos = trailBase + 4;
                if (ok && lo16 >= 0xDC00 && lo16 <= 0xDFFF) {
                    cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo16 - 0xDC00u));
                } else {
                    p->pos = save; /* not a pair: the lead stands alone */
                }
            }
            n->kind = N_LITERAL;
            n->cp = cp;
            if (cp < 0x80) {
                n->blen = 1;
                n->byte = (unsigned char)cp;
                n->seq[0] = (unsigned char)cp;
            } else {
                unsigned char enc[4];
                n->blen = (unsigned char)utf8_encode_cp(cp, enc);
                memcpy(n->seq, enc, n->blen);
                n->byte = n->seq[0];
            }
            return n;
        }
        case 'p': case 'P': {
            /* the Unicode property escape — \p{gc=Lu},
             * \p{Script=Greek}, \p{Math}, \p{Assigned}, \P{…} for the
             * negation. Unicode-flag only (Annex B has no such atom).
             * The tables are generated from node itself
             * (tools/gen-unicode-properties.js) — mikro carries no
             * other truth. */
            if (!p->unicode) {
                parser_fail(p,
                    "the \\p{...} property escapes ride the "
                    "unicode-flag tier (not in the Mikro profile)",
                    escPos);
                return NULL;
            }
            size_t brace = escPos; /* the escape starts at escPos */
            if (peek(p) != '{') {
                parser_fail(p, "invalid property escape", escPos);
                return NULL;
            }
            p->pos++; /* '{' */
            size_t nameStart = p->pos;
            size_t nameEnd = p->pos;
            while (p->pos < p->len && p->s[p->pos] != '}') {
                if (p->s[p->pos] == '\\') {
                    parser_fail(p, "invalid property escape", escPos);
                    return NULL;
                }
                nameEnd = ++p->pos;
            }
            if (p->pos >= p->len) {
                parser_fail(p, "unterminated property escape", escPos);
                return NULL;
            }
            p->pos++; /* '}' */
            uint16_t prop = 0;
            if (!rx_alias_lookup(p->s + nameStart, nameEnd - nameStart,
                                 &prop)) {
                parser_fail(p, p->inClass ? "invalid property name in character class"
                                          : "invalid property name",
                            brace);
                return NULL;
            }
            if (!p->inClass && p->unicode && p->ignoreCase) {
                /* /iu standalone atom: the spec's case-insensitive
                 * property is the fold-closed range set — mint a plain
                 * class instead of the case-sharp N_PROP (which would
                 * miss the K→k→212A orbit etc.). Ranges fold first,
                 * then the \P complement — the class law. */
                RxClass rc = {0};
                if (rc_add_prop(&rc, prop, 0) || rc_fold_close(&rc) ||
                    (c == 'P' && rc_invert(&rc))) {
                    rc_free(&rc);
                    parser_fail(p, "out of memory", p->pos);
                    return NULL;
                }
                n->kind = N_CLASS;
                n->cpRanges = rc.data;
                n->cpRangeCount = rc.count;
                n->negated = 0;
                rc.data = NULL;
                if (n->cpRanges && own_add(p, n->cpRanges)) {
                    parser_fail(p, "out of memory", p->pos);
                    return NULL;
                }
                return n;
            }
            n->kind = N_PROP;
            n->cp = prop;                   /* 439 props: rides cp */
            n->negated = (c == 'P');
            return n;
        }
        case 'b':
            if (p->inClass) { n->kind = N_LITERAL; n->byte = 0x08; n->cp = 0x08; return n; }
            n->kind = N_BOUNDARY; return n;
        case 'B':
            if (p->inClass) {
                if (p->unicode) {
                    /* the Annex-B \B-as-literal is off under u */
                    parser_fail(p, "invalid identity escape "
                                   "in unicode pattern", escPos);
                    return NULL;
                }
                n->kind = N_LITERAL; n->byte = 'B'; n->cp = 'B'; return n;
            }
            n->kind = N_NOT_BOUNDARY; return n;
        default:
            /* backreference : \1..\9, single digit. In a class
             * under u it is an early error; outside, the group-total
             * check at the end of the parse owns the refusal. V8's
             * non-unicode truth (probed): unset or empty captures make
             * the backref zero-width; \nn multi-digit and refs past
             * the group total refuse loudly — node's Annex-B octal
             * fallback, out-of-profile in the row. */
            if (c >= '0' && c <= '9') {
                if (p->inClass) {
                    /* [\1]: class atoms never carry backrefs (node
                     * rejects in both modes) */
                    parser_fail(p, "backreference in character class "
                                   "is not in the Mikro profile", escPos);
                    return NULL;
                }
                if (p->pos < p->len && p->s[p->pos] >= '0' && p->s[p->pos] <= '9')
                    parser_fail(p, "multi-digit backreferences are not in "
                                  "the Mikro profile", escPos);
                n->kind = N_BACKREF;
                n->byte = (unsigned char)(c - '0');
                return n;
            }
            if (p->unicode) {
                /* Annex B is off under u: an identity escape is legal
                 * only for the syntax characters, '/', and (in a class)
                 * '-'. Every other code point refuses loudly
                 * (bh.1.4; node probed). */
                int isSyntax = strchr("^$\\.*+?()[]{}|", c) != NULL;
                int isDash = (c == '-' && p->inClass);
                if (c < 128 && (isSyntax || c == '/' || isDash)) {
                    n->kind = N_LITERAL;
                    n->byte = (unsigned char)c;
                    n->cp = (unsigned char)c;
                    n->blen = 1;
                    n->seq[0] = (unsigned char)c;
                    return n;
                }
                parser_fail(p, "invalid identity escape in unicode pattern",
                            escPos);
                return NULL;
            }
            /* identity escapes: Annex-B lets any non-alphanumeric
             * ASCII stand for itself (ajv's URI regexes carry \: and \#;
             * rule is SourceCharacter-but-not-identifier-part). The
             * letters and digits default arms above own their faces
             * (classes, backrefs); everything else non-alnum, space
             * included, is a literal here */
            if ((unsigned char)c < 128 && !isalnum((unsigned char)c)) {
                n->kind = N_LITERAL;
                n->byte = (unsigned char)c;
                n->cp = (unsigned char)c;
                return n;
            }
            if (c == '0') {
                /* \0: the NUL octal — the Annex-B octal family stays
                 * loudly out (the same class as node's \1-with-no-group
                 * fallback, out-of-profile with the backrefs row) */
                parser_fail(p, "unsupported escape sequence", escPos);
                return NULL;
            }
            parser_fail(p, "unsupported escape sequence", escPos);
            return NULL;
    }
}

static int parse_digits(ReParser* p, int* out) {
    int n = 0, seen = 0;
    while (peek(p) >= '0' && peek(p) <= '9') {
        n = n <= RE_MAX_REPEAT ? n * 10 + (peek(p) - '0') : RE_MAX_REPEAT;
        if (n > RE_MAX_REPEAT) n = RE_MAX_REPEAT;
        p->pos++;
        seen = 1;
    }
    if (!seen) return -1;
    *out = n;
    return 1;
}

static uint32_t cp_simple_fold(uint32_t cp);
static uint32_t cp_other_case(uint32_t cp);
static uint32_t utf8_decode(const unsigned char* s, int blen);
static int utf8_encode_cp(uint32_t cp, unsigned char* out);

/* encode a code point to its UTF-8 sequence (len out); handles astral
 * too (\u{1F600} literals — ) */
static int utf8_encode_cp(uint32_t cp, unsigned char* out) {
    if (cp < 0x80) { out[0] = (unsigned char)cp; return 1; }
    if (cp < 0x800) {
        out[0] = (unsigned char)(0xC0 | (cp >> 6));
        out[1] = (unsigned char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (unsigned char)(0xE0 | (cp >> 12));
        out[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (unsigned char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (unsigned char)(0xF0 | (cp >> 18));
    out[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (unsigned char)(0x80 | (cp & 0x3F));
    return 4;
}

/* — the unicode-mode class machinery — */

static int builtin_ranges(char which, int negated, RxClass* rc) {
    static const RxRange d_[] = {{0x30,0x39}};
    static const RxRange w_[] = {{0x30,0x39},{0x41,0x5A},{0x61,0x7A},{0x5F,0x5F}};
    static const RxRange s_[] = {{0x09,0x0D},{0x20,0x20}};
    const RxRange* t; uint32_t n;
    switch ((char)(which | 32)) {
        case 'd': t = d_; n = 1; break;
        case 'w': t = w_; n = 4; break;
        default:  t = s_; n = 2; break; /* 's' */
    }
    if (which == 's' || which == 'S') {
        /* u-mode \s is node-true: White_Space property minus U+0085
         * (nel is not JS whitespace) plus U+FEFF (ZWNBSP is) */
        uint16_t ws;
        if (rx_alias_lookup("White_Space", 11, &ws)) {
            RxPropSpan sp = rx_prop_tab[ws];
            if (!negated) {
                for (uint32_t i = 0; i < sp.count; i++) {
                    RxRange r = rx_ranges_pool[sp.offset + i];
                    /* carve out 0x85 */
                    if (r.first <= 0x85 && r.last >= 0x85) {
                        if (r.first < 0x85)
                            if (rc_add_range(rc, r.first, 0x84)) return -1;
                        if (r.last > 0x85)
                            if (rc_add_range(rc, 0x86, r.last)) return -1;
                    } else {
                        if (rc_add_range(rc, r.first, r.last)) return -1;
                    }
                }
                return rc_add_range(rc, 0xFEFF, 0xFEFF);
            }
            /* negated: complement of the same set */
            RxClass inv;
            memset(&inv, 0, sizeof inv);
            if (builtin_ranges('s', 0, &inv)) { rc_free(&inv); return -1; }
            int rc_rc = rc_invert(&inv);
            if (rc_rc) { rc_free(&inv); return -1; }
            for (uint32_t i = 0; i < inv.count; i++)
                if (rc_add_range(rc, inv.data[2*i], inv.data[2*i+1])) { rc_free(&inv); return -1; }
            rc_free(&inv);
            return 0;
        }
        /* the table lookup cannot fail (binary prop) — fall back to ASCII */
    }
    if (!negated) {
        for (uint32_t i = 0; i < n; i++)
            if (rc_add_range(rc, t[i].first, t[i].last)) return -1;
        return 0;
    }
    uint32_t next = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (t[i].first > next && rc_add_range(rc, next, t[i].first - 1)) return -1;
        next = t[i].last + 1;
    }
    if (next <= 0x10FFFF && rc_add_range(rc, next, 0x10FFFF)) return -1;
    return 0;
}

/* one raw code-point atom from the pattern bytes (class context);
 * pair-join via rx_cp_at — a wtf-8 lead/trail run is one
 * member, and the raw 4-byte file form decodes the same */
static int next_raw_cp(ReParser* p, uint32_t* out) {
    unsigned char c = (unsigned char)p->s[p->pos];
    if (c < 0x80) { *out = c; p->pos++; return 1; }
    size_t w = 0;
    uint32_t cp = rx_cp_at(p->s, p->len, p->pos, &w);
    if (cp == 0xFFFD && w == 1) {
        parser_fail(p, "invalid UTF-8 sequence in pattern", p->pos);
        return 0;
    }
    *out = cp;
    p->pos += w;
    return 1;
}

/* The u-mode class: members are code points, negation complements over
 * the full domain, ranges span astral bounds, \p/\P union in place.
 * Negated-class-with-astral-member is legal here — the complement
 * is exact. */
static ReNode* parse_class_unicode(ReParser* p, size_t classStart) {
    ReNode* n = node_new(p);
    if (!n) return NULL;
    p->pos++; /* consume '[' */
    p->inClass = 1;
    n->kind = N_CLASS;
    RxClass rc;
    memset(&rc, 0, sizeof rc);
    if (accept(p, '^')) n->negated = 1;
    for (;;) {
        if (p->pos >= p->len) {
            parser_fail(p, "unterminated character class", classStart);
            rc_free(&rc);
            return NULL;
        }
        if (peek(p) == ']') {
            p->pos++; /*  the empty class closes here per JS */
            p->inClass = 0;
            break;
        }
        size_t atomPos = p->pos;
        (void)atomPos;
        /* — one member atom — */
        ReNode* e = NULL;      /* the escaped atom (literal/prop/class) */
        uint32_t cp = 0;
        int atomIsCp = 0;
        if (peek(p) == '\\') {
            size_t escPos = p->pos;
            p->pos++;
            e = parse_escape(p, escPos);
            if (!e) { rc_free(&rc); return NULL; }
            if (e->kind == N_PROP) {
                /* a property escape as a member — union it */
                if (peek(p) == '-' && p->pos + 1 < p->len && p->s[p->pos + 1] != ']') {
                    parser_fail(p, "property escape as character class "
                                   "range endpoint", p->pos);
                    rc_free(&rc);
                    return NULL;
                }
                if (rc_add_prop(&rc, (uint16_t)e->cp, e->negated)) {
                    rc_free(&rc);
                    return NULL;
                }
                continue;
            }
            if (e->kind == N_CLASS) {
                /* a builtin class as a member — union it */
                if (peek(p) == '-' && p->pos + 1 < p->len && p->s[p->pos + 1] != ']') {
                    parser_fail(p, "class escape as character class "
                                   "range endpoint", p->pos);
                    rc_free(&rc);
                    return NULL;
                }
                /* recover which builtin: re-read the escape letter */
                char which = (char)p->s[escPos + 1];
                if (which == 'D' || which == 'W' || which == 'S')
                    builtin_ranges((char)(which | 32), 1, &rc);
                else
                    builtin_ranges(which, 0, &rc);
                continue;
            }
            if (e->kind != N_LITERAL) {
                parser_fail(p, "escape in character class cannot start "
                               "a range", escPos);
                rc_free(&rc);
                return NULL;
            }
            cp = e->cp;
            atomIsCp = 1;
        } else {
            size_t w = 0;
            if (!next_raw_cp(p, &cp)) { rc_free(&rc); return NULL; }
            atomIsCp = 1;
            (void)w;
        }
        (void)atomIsCp;
        /* — a range? — */
        if (peek(p) == '-' && p->pos + 1 < p->len && p->s[p->pos + 1] != ']') {
            size_t dashPos = p->pos;
            p->pos++; /* '-' */
            ReNode* hiEsc = NULL;
            uint32_t hi = 0;
            if (peek(p) == '\\') {
                size_t escPos = p->pos;
                p->pos++;
                hiEsc = parse_escape(p, escPos);
                if (!hiEsc) { rc_free(&rc); return NULL; }
                if (hiEsc->kind == N_PROP || hiEsc->kind == N_CLASS) {
                    parser_fail(p, "escape as character class range "
                                   "endpoint", escPos);
                    rc_free(&rc);
                    return NULL;
                }
                hi = hiEsc->cp;
            } else if (!next_raw_cp(p, &hi)) {
                rc_free(&rc);
                return NULL;
            }
            if (hi < cp) {
                parser_fail(p, "class range is out of order", dashPos);
                rc_free(&rc);
                return NULL;
            }
            if (rc_add_range(&rc, cp, hi)) { rc_free(&rc); return NULL; }
            continue;
        }
        if (rc_add_range(&rc, cp, cp)) { rc_free(&rc); return NULL; }
    }
    p->inClass = 0;
    if (p->ignoreCase && rc_fold_close(&rc)) {
        parser_fail(p, "out of memory", p->pos);
        rc_free(&rc);
        return NULL;
    }
    if (n->negated && rc_invert(&rc)) {
        parser_fail(p, "out of memory", p->pos);
        rc_free(&rc);
        return NULL;
    }
    n->cpRanges = rc.data;
    n->cpRangeCount = rc.count;
    rc.data = NULL; /* ownership moves to the arena's owned list */
    if (n->cpRanges && own_add(p, n->cpRanges)) {
        parser_fail(p, "out of memory", p->pos);
        return NULL;
    }
    n->negated = 0; /* the complement lives in the ranges now */
    return n;
}

static ReNode* parse_class(ReParser* p, size_t classStart) {
    if (p->unicode) return parse_class_unicode(p, classStart);
    ReNode* n = node_new(p);
    if (!n) return NULL;
    p->pos++; /* consume '[' */
    p->inClass = 1;
    n->kind = N_CLASS;
    if (accept(p, '^')) n->negated = 1;
    /* a negated class over multibyte members cannot be represented as a
     * byte set (the complement of "the bytes of ä" swallows innocent
     * lead bytes — [^ä] would refuse é) — loud, per the profile doctrine */
    int negatedClass = n->negated;
    /* members that need range lists (\s \S and the u-mode
     * builtins) accumulate here; purely-byte members still take the
     * bits path. At ']' the union lands on the node; negated classes
     * over pure-range members are inverted (u-mode law), negated
     * classes mixing bytes and ranges refuse loudly. */
    RxClass rcacc;
    memset(&rcacc, 0, sizeof rcacc);
    for (;;) {
        if (p->pos >= p->len) { parser_fail(p, "unterminated character class", classStart); return NULL; }
        unsigned char c = (unsigned char)p->s[p->pos++];
        if (c == ']') {
            p->inClass = 0;
            if (rcacc.count) {
                if (negatedClass) {
                    /* the authored negation complements the
                     * union of member kinds — fold the ASCII byte
                     * members in as singleton ranges (bytes ≡ code
                     * points there), then invert the union, and clear
                     * the bits so membership is decided by ranges
                     * alone. Exact for ASCII members; non-ASCII
                     * members already refused at their member site. */
                    if (bits_any(n->bits)) {
                        for (int b = 0; b < 256; b++)
                            if (bit_test(n->bits, (unsigned char)b) &&
                                rc_add_range(&rcacc, (uint32_t)b, (uint32_t)b)) {
                                parser_fail(p, "out of memory", p->pos);
                                rc_free(&rcacc);
                                return NULL;
                            }
                        memset(n->bits, 0, sizeof n->bits);
                    }
                    if (rc_invert(&rcacc)) {
                        parser_fail(p, "out of memory", p->pos);
                        rc_free(&rcacc);
                        return NULL;
                    }
                }
                n->cpRanges = rcacc.data;
                n->cpRangeCount = rcacc.count;
                n->negated = 0; /* ranges carry the meaning now */
                if (n->cpRanges && own_add(p, n->cpRanges)) {
                    parser_fail(p, "out of memory", p->pos);
                    return NULL;
                }
            } else rc_free(&rcacc);
            break; } /*  the empty
            * class closes here per JS — `[]` valid, matches nothing;
            * `[^]` valid, matches any char — never "unterminated" */
        unsigned char lo = c;
        if (c == '\\') {
            size_t escPos = p->pos - 1;
            ReNode* e = parse_escape(p, escPos);
            if (!e) return NULL;
            if (e->kind == N_LITERAL) {
                if (e->cp > 0x7F) {
                    /* a high escape: the member is the whole sequence
                     * (byte-set law); but a following '-' makes it a
                     * range endpoint beyond ASCII — refuse loudly,
                     * exactly the unescaped-multibyte law */
                    if (peek(p) == '-' && p->pos + 1 < p->len &&
                        p->s[p->pos + 1] != ']') {
                        parser_fail(p, "class ranges beyond ASCII are not in the Mikro "
                                       "profile (code-unit ranges need the unicode "
                                       "tier)", classStart);
                        return NULL;
                    }
                    for (int k = 0; k < e->blen; k++)
                        bit_set(n->bits, e->seq[k]);
                    if (p->ignoreCase) {
                        uint32_t cp = utf8_decode(e->seq, e->blen);
                        uint32_t fo = cp_other_case(cp);
                        if (fo != cp) {
                            unsigned char ob[4];
                            int obn = utf8_encode_cp(fo, ob);
                            for (int k = 0; k < obn; k++)
                                if (ob[k] != e->seq[k]) bit_set(n->bits, ob[k]);
                        }
                    }
                    if (negatedClass) {
                        parser_fail(p, "negated classes with non-ASCII "
                                       "members are not in the Mikro profile "
                                       "(byte-set complementation is "
                                       "unsound there)", escPos);
                        return NULL;
                    }
                    free_forest(e);
                    continue;
                }
                lo = e->byte;
                free_forest(e);
            } else {
                /* union the member class: negated builtins contribute
                 * their complement as plain members; the class's own
                 * negation is an author-level flag and stays untouched */
                for (int i = 0; i < 8; i++)
                    n->bits[i] |= e->negated ? ~e->bits[i] : e->bits[i];
                if (e->cpRanges) {
                    for (uint32_t i = 0; i < e->cpRangeCount; i++)
                        if (rc_add_range(&rcacc, e->cpRanges[2*i],
                                         e->cpRanges[2*i+1])) {
                            parser_fail(p, "out of memory", p->pos);
                            rc_free(&rcacc);
                            return NULL;
                        }
                }
                free_forest(e);
                continue;
            }
        }
        if (c >= 0xC2) {
            /* an unescaped multibyte character member: decode the whole
             * sequence straight from the pattern bytes */
            int blen = (c <= 0xDF) ? 2 : (c <= 0xEF) ? 3 : 4;
            if ((size_t)blen > p->len - p->pos + 1) {
                parser_fail(p, "truncated UTF-8 sequence in pattern", p->pos - 1);
                return NULL;
            }
            for (int k = 0; k < blen; k++)
                bit_set(n->bits, (unsigned char)p->s[p->pos - 1 + (size_t)k]);
            if (p->ignoreCase) {
                unsigned char sb[4];
                memcpy(sb, p->s + p->pos - 1, (size_t)blen);
                uint32_t cp = utf8_decode(sb, blen);
                uint32_t fo = cp_other_case(cp);
                if (fo != cp) {
                    unsigned char ob[4];
                    int obn = utf8_encode_cp(fo, ob);
                    for (int k = 0; k < obn; k++)
                        if (ob[k] != sb[k]) bit_set(n->bits, ob[k]);
                }
            }
            p->pos += (size_t)blen - 1;
            if (negatedClass) {
                parser_fail(p, "negated classes with non-ASCII members are not in the "
                               "Mikro profile (byte-set complementation "
                               "is unsound there)", p->pos - 1);
                return NULL;
            }
            if (peek(p) == '-' && p->pos + 1 < p->len &&
                p->s[p->pos + 1] != ']') {
                parser_fail(p, "class ranges beyond ASCII are not in the Mikro "
                               "profile (code-unit ranges need the unicode "
                               "tier)", classStart);
                return NULL;
            }
            continue;
        }
        if (peek(p) == '-' && p->pos + 1 < p->len && p->s[p->pos + 1] != ']') {
            p->pos++; /* '-' */
            unsigned char hi;
            unsigned char hc = (unsigned char)p->s[p->pos++];
            if (hc == '\\') {
                ReNode* e = parse_escape(p, p->pos - 1);
                if (!e || e->kind != N_LITERAL) {
                    parser_fail(p, "class range must be a single byte", p->pos - 1);
                    return NULL;
                }
                hi = e->byte;
                free_forest(e);
            } else {
                hi = hc;
            }
            if (hi < lo) { parser_fail(p, "class range is out of order", classStart); return NULL; }
            if (lo > 0x7F || hi > 0x7F) {
                parser_fail(p, "class ranges beyond ASCII are not in the Mikro "
                               "profile (code-unit ranges need the unicode "
                               "tier)", classStart);
                return NULL;
            }
            class_add_range(n->bits, lo, hi, p->ignoreCase);
        } else {
            if (p->ignoreCase) class_add_range(n->bits, lo, lo, 1);
            else bit_set(n->bits, lo);
        }
    }
    return n;
}

/* Annex B (node-probed): a `{` at atom start is a quantifier-shape
 * when it opens `{n}` `{n,}` `{n,m}` — such a token quantifies nothing
 * ("Nothing to repeat"). Only when it cannot begin a quantifier is it
 * the literal `{` (/{/, /x{/, /a{,2}/, /{,1}/). */
static int quantifier_shape(const char* s, size_t pos, size_t len) {
    size_t j = pos + 1;
    if (j >= len || s[j] < '0' || s[j] > '9') return 0;
    while (j < len && s[j] >= '0' && s[j] <= '9') j++;
    if (j >= len) return 0;
    if (s[j] == '}') return 1;          /* {n} */
    if (s[j] != ',') return 0;          /* not a quantifier */
    j++;
    while (j < len && s[j] >= '0' && s[j] <= '9') j++;
    return j < len && s[j] == '}';      /* {n,} / {n,m} */
}

static ReNode* parse_atom(ReParser* p) {
    int c = peek(p);
    if (c < 0) { parser_fail(p, "unexpected end of pattern", p->pos); return NULL; }

    if (c == '(') {
        size_t groupPos = p->pos;
        p->pos++;
        int nonCapturing = 0;
        int lookNeg = -1;   /*  0 = (?=, 1 = (?!; -1 = not lookahead */
        if (p->pos + 1 < p->len && p->s[p->pos] == '?' && p->s[p->pos + 1] == ':') {
            nonCapturing = 1;
            p->pos += 2;
        } else if (p->pos + 1 < p->len && p->s[p->pos] == '?' &&
                   (p->s[p->pos + 1] == '=' || p->s[p->pos + 1] == '!')) {
            /* lookahead : zero-width, no capture slot, the
             * captures inside persist on success */
            lookNeg = p->s[p->pos + 1] == '!' ? 1 : 0;
            p->pos += 2;
        } else if (peek(p) == '?' && p->pos + 1 < p->len) {
            char k1 = p->s[p->pos + 1];
            if (k1 == '<' && p->pos + 2 < p->len &&
                (p->s[p->pos + 2] == '=' || p->s[p->pos + 2] == '!'))
                parser_fail(p, "lookbehind is not in the Mikro profile "
                              "(await the lookbehind tier)", groupPos);
            else if (k1 == '<')
                parser_fail(p, "named groups are not in the Mikro profile "
                              "(await the named-groups tier)", groupPos);
            else
                parser_fail(p, "only non-capturing groups (?:…), "
                              "lookahead (?=…) and (?!…) are in the Mikro "
                              "profile", groupPos);
            return NULL;
        } else if (peek(p) == '?') {
            parser_fail(p, "only non-capturing groups (?:…) are in the Mikro profile", groupPos);
            return NULL;
        }
        if (lookNeg >= 0) {
            ReNode* look = node_new(p);
            if (!look) return NULL;
            look->kind = N_LOOK;
            look->min = lookNeg;
            look->body = parse_alt(p);
            if (p->err) return NULL;
            if (!accept(p, ')')) { parser_fail(p, "unterminated group", groupPos); return NULL; }
            if (!look->body) {
                /* (?=) mints a zero-width assertion over N_EMPTY */
                ReNode* empty = node_new(p);
                if (!empty) return NULL;
                empty->kind = N_EMPTY;
                look->body = empty;
            }
            return look;
        }
        int groupIdx = 0;
        if (!nonCapturing) {
            if (p->ngroups + 1 > RE_MAX_GROUPS) { parser_fail(p, "too many groups (max 64)", groupPos); return NULL; }
            groupIdx = (int)(++p->ngroups);
        }
        ReNode* open = node_new(p);
        if (!open) return NULL;
        open->kind = N_GROUP_START;
        open->groupOf = groupIdx;

        ReNode* body = parse_alt(p);
        if (p->err) return NULL;
        if (!accept(p, ')')) { parser_fail(p, "unterminated group", groupPos); return NULL; }
        if (!body) {
            /* () mints an empty body riding N_EMPTY */
            ReNode* empty = node_new(p);
            if (!empty) return NULL;
            empty->kind = N_EMPTY;
            body = empty;
        }

        ReNode* close = node_new(p);
        if (!close) return NULL;
        close->kind = N_GROUP_END;
        close->groupOf = groupIdx;

        /* thread the sequence: open -> body -> close */
        open->next = body;
        /* find the tail of body and append close */
        ReNode* tail = body;
        while (tail->next) tail = tail->next;
        tail->next = close;
        return open;
    }

    if (c == '[') return parse_class(p, p->pos);

    if (c == '.') {
        p->pos++;
        ReNode* n = node_new(p);
        if (!n) return NULL;
        n->kind = N_DOT;
        return n;
    }

    if (c == '^') {
        p->pos++;
        ReNode* n = node_new(p);
        if (!n) return NULL;
        n->kind = N_ANCHOR_S;
        return n;
    }

    if (c == '$') {
        p->pos++;
        ReNode* n = node_new(p);
        if (!n) return NULL;
        n->kind = N_ANCHOR_E;
        return n;
    }

    if (c == '\\') {
        size_t escPos = p->pos;
        p->pos++;
        return parse_escape(p, escPos);
    }

    /* `]` bare is a literal byte in the web reality (Annex B) — the
     * molnos repairTruncatedJson counters use /]/g. `)` stays a hard
     * error: unmatched parens are structural corruption in this design.
     * Under u the Annex-B extension does not exist (unicode_restricted_
     * brackets): bare brackets refuse loudly. */
    if (c == ']') {
        if (p->unicode) {
            parser_fail(p, "unmatched ']' in unicode pattern", p->pos);
            return NULL;
        }
        p->pos++;
        ReNode* n = node_new(p);
        if (!n) return NULL;
        n->kind = N_LITERAL;
        n->blen = 1;
        n->seq[0] = ']';
        n->byte = ']';
        n->cp = ']';
        return n;
    }
    if (strchr(")", c)) {
        parser_fail(p, "unmatched closing punctuator", p->pos);
        return NULL;
    }
    if (strchr("*+?", c)) {
        parser_fail(p, "quantifier without a preceding expression", p->pos);
        return NULL;
    }
    /* `{`/`}` bare are literal bytes (Annex B web reality) — patterns like
     * /{/g and /}/g count braces in the repairTruncatedJson counters.
     * A quantifier-shape `{` at atom start is "nothing to repeat"
     * (node-probed: /{1}/, /{1,}x/, /{n,m}/y all throw) — a quantifier
     * needs a preceding atom; /x{1}{1,}/ fails at its second quantifier
     * the same way. Under u: refused. */
    if (c == '{') {
        if (quantifier_shape(p->s, p->pos, p->len)) {
            parser_fail(p, "quantifier without a preceding expression", p->pos);
            return NULL;
        }
        if (p->unicode) {
            parser_fail(p, "unmatched '{' in unicode pattern", p->pos);
            return NULL;
        }
        p->pos++;
        ReNode* n = node_new(p);
        if (!n) return NULL;
        n->kind = N_LITERAL;
        n->blen = 1;
        n->seq[0] = (unsigned char)c;
        n->byte = (unsigned char)c;
        n->cp = (unsigned char)c;
        return n;
    }
    if (c == '}') {
        if (p->unicode) {
            parser_fail(p, "unmatched '{' in unicode pattern", p->pos);
            return NULL;
        }
        p->pos++;
        ReNode* n = node_new(p);
        if (!n) return NULL;
        n->kind = N_LITERAL;
        n->blen = 1;
        n->seq[0] = (unsigned char)c;
        n->byte = (unsigned char)c;
        n->cp = (unsigned char)c;
        return n;
    }

    p->pos++;
    ReNode* n = node_new(p);
    if (!n) return NULL;
    n->kind = N_LITERAL;
    /* the pattern byte at hand: a UTF-8 lead gathers its full sequence —
     * one atom per pattern character, so repeats/anchors/case-folds
     * apply per character (V8 non-unicode truth). The pattern text is
     * always the wire form of a 16-bit string: sequences are valid or
     * the parse is loudly rejected. : under u, a well-formed
     * lead/trail pair in the pattern bytes (the wtf-8 re-encode of a
     * JS source string keeps the halves back to back) is one code
     * point — the same join the subject decoder does. */
    if (p->unicode && c == 0xED) {
        unsigned char b1 = (unsigned char)p->s[p->pos];
        if (p->pos + 5 <= p->len) {
            unsigned char b2 = (unsigned char)p->s[p->pos + 1];
            unsigned char b3 = (unsigned char)p->s[p->pos + 2];
            unsigned char b4 = (unsigned char)p->s[p->pos + 3];
            unsigned char b5 = (unsigned char)p->s[p->pos + 4];
            /* c is p->s[p->pos - 1]; b1..b5 continue the sequence */
            if (b1 >= 0xA0 && b1 <= 0xBB && b2 >= 0x80 && b2 <= 0xBF &&
                b3 == 0xED && b4 >= 0xB0 && b4 <= 0xBF && b5 >= 0x80 && b5 <= 0xBF) {
                memcpy(n->seq, p->s + p->pos - 1, 6);
                n->blen = 6;
                {
                    uint32_t hi = (((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(b1 & 0x3F) << 6) | (uint32_t)(b2 & 0x3F)) - 0xD800u;
                    uint32_t lo = (((uint32_t)(b3 & 0x0F) << 12) | ((uint32_t)(b4 & 0x3F) << 6) | (uint32_t)(b5 & 0x3F)) - 0xDC00u;
                    n->cp = 0x10000u + (hi << 10) + lo;
                }
                p->pos += 5;
                return n;
            }
        }
    }
    if (c >= 0xC2) {
        int blen = (c <= 0xDF) ? 2 : (c <= 0xEF) ? 3 : 4;
        if ((size_t)blen > p->len - p->pos + 1) {
            parser_fail(p, "truncated UTF-8 sequence in pattern", p->pos - 1);
            return NULL;
        }
        for (int k = 1; k < blen; k++) {
            if (((unsigned char)p->s[p->pos - 1 + (size_t)k] & 0xC0) != 0x80) {
                parser_fail(p, "invalid UTF-8 sequence in pattern", p->pos - 1);
                return NULL;
            }
        }
        n->blen = (unsigned char)blen;
        for (int k = 0; k < blen; k++)
            n->seq[k] = (unsigned char)p->s[p->pos - 1 + (size_t)k];
        if (p->unicode)
            n->cp = utf8_decode(n->seq, blen);
        p->pos += (size_t)blen - 1;
        return n;
    }
    n->blen = 1;
    n->seq[0] = (unsigned char)c;
    n->byte = (unsigned char)c;
    n->cp = (unsigned char)c;
    return n;
}

static void chain(ReNode* head, ReNode* next) {
    while (head->next) head = head->next;
    head->next = next;
}

/* parse a sequence of terms; alternation handled by parse_alt */
static ReNode* parse_seq(ReParser* p) {
    ReNode* head = NULL, **tail = &head;
    while (p->pos < p->len) {
        int c = peek(p);
        if (c == '|' || c == ')') break;
        ReNode* atom = parse_atom(p);
        if (!atom) return NULL;
        /* the Annex-B QuantifiableAssertion extension is off
         * under u — an anchor, boundary or lookaround may not take a
         * quantifier (unicode_restricted_quantifiable_assertion). */
        if (p->unicode) {
            ReKind k = atom->kind;
            if (k == N_ANCHOR_S || k == N_ANCHOR_E ||
                k == N_BOUNDARY || k == N_NOT_BOUNDARY || k == N_LOOK) {
                int qc = peek(p);
                if (qc == '*' || qc == '+' || qc == '?' || qc == '{') {
                    parser_fail(p, "quantifiable assertion is not in "
                                   "the Mikro profile's unicode grammar",
                                p->pos);
                    return NULL;
                }
            }
        }
        /* quantifier? — a `{` only when it opens a quantifier shape
         * (`{n}`/`{n,}`/`{n,m}`); a non-shaped `{` is the next atom,
         * minted as a literal (Annex B, node-probed: /x{/, /a{,}/,
         * /a{x}/, /a{1/ are literal patterns) */
        int q = peek(p);
        if (q == '*' || q == '+' || q == '?' ||
            (q == '{' && quantifier_shape(p->s, p->pos, p->len))) {
            size_t qPos = p->pos;
            ReNode* rep = node_new(p);
            if (!rep) return NULL;
            rep->kind = N_REPEAT;
            rep->body = atom;
            if (q == '*') { rep->min = 0; rep->max = RE_INF; p->pos++; }
            else if (q == '+') { rep->min = 1; rep->max = RE_INF; p->pos++; }
            else if (q == '?') { rep->min = 0; rep->max = 1; p->pos++; }
            else {
                p->pos++; /* '{' */
                int n = 0;
                uint32_t m = RE_INF; /* RE_INF wraps to -1 when stored in
                                        rep->max (int), which rep_k reads
                                        back via n->max < 0 */
                if (parse_digits(p, &n) != 1) { parser_fail(p, "expected a repeat count", qPos); return NULL; }
                if (accept(p, ',')) {
                    if (peek(p) == '}') { m = RE_INF; }
                    else { int mm = 0; if (parse_digits(p, &mm) != 1) { parser_fail(p, "expected a repeat count", qPos); return NULL; } m = (uint32_t)mm; }
                } else {
                    m = (uint32_t)n;
                }
                if (!accept(p, '}')) { parser_fail(p, "expected '}' in repeat", qPos); return NULL; }
                if (m < (uint32_t)n) { parser_fail(p, "repeat range is out of order", qPos); return NULL; }
                rep->min = n;
                rep->max = (int)m;
            }
            /* `?` after a quantifier: lazy — fewest reps wins */
            if (peek(p) == '?') {
                rep->lazy = 1;
                p->pos++;
            }
            atom = rep;
        }
        *tail = atom;
        while (*tail) tail = &(*tail)->next;
    }
    return head;
}

static ReNode* parse_alt(ReParser* p) {
    ReNode* first = parse_seq(p);
    if (p->err) return NULL;
    if (peek(p) != '|') return first;
    ReNode* alt = node_new(p);
    if (!alt) return NULL;
    alt->kind = N_ALT;
    alt->body = first;
    /* collect remaining branches */
    ReNode** link = &alt->other;
    while (accept(p, '|')) {
        ReNode* branch = parse_seq(p);
        if (p->err) return NULL;
        ReNode* node = node_new(p);
        if (!node) return NULL;
        node->kind = N_ALT;
        node->body = branch;
        *link = node;
        link = &node->other;
    }
    return alt;
}

/* link every alternative branch's tail to the alternative's own next
 * (the shared continuation). alt branches are built as independent
 * chains; this patch wires them back into the sequence. Walks the arena
 * (each node visited exactly once), never a linked chain — patching a
 * branch tail redirects it to the continuation, so walking patched
 * chains would loop on nested patterns. */
static ReNode* rewrite_optional_groups(ReParser* p, ReNode* root);
/* the picomatch twin: the
 * greedy optional group rewrites into an alternation (A Y | Y).
 *
 * the engine law this closes: run() is recursive-descent returning
 * one outcome per body call. When an optional group's body holds its
 * own choices (picomatch's globstar: a lazy repeat under a lookahead)
 * and the continuation after the group fails, the retry needs the
 * body's next inner alternative — single-shot run() cannot ask. The
 * N_ALT arm re-runs whole branches, re-enumerating every inner choice
 * each time; rewriting gives the continuation independent full
 * attempts per body outcome. Greedy preference (the body-first
 * branch runs first) keeps the law identical.
 *
 * Scope gate: min 0, max 1, not lazy, and the body a group — single
 * atoms keep the plain repeat (no inner choices to miss). */
static ReNode* rewrite_optional_groups(ReParser* p, ReNode* root) {
    for (uint32_t i = 0; i < p->arenaCount; i++) {
        ReNode* rep = p->arena[i];
        if (rep->kind != N_REPEAT || rep->lazy) continue;
        if (rep->min != 0 || rep->max != 1) continue;
        if (!rep->body || rep->body->kind != N_GROUP_START) continue;
        ReNode* cont = rep->next;
        if (!cont) continue; /* tail optionals fail over fine */

        ReNode* altHead = node_new(p);
        ReNode* grab2 = node_new(p);
        ReNode* empty = node_new(p);
        if (!altHead || !grab2 || !empty) { p->err = "out of memory"; return NULL; }
        empty->kind = N_EMPTY;
        empty->next = cont;
        altHead->kind = N_ALT;
        altHead->body = rep->body; /* branch 1: the group, tail -> cont */
        ReNode* t = rep->body;
        while (t->next) t = t->next;
        t->next = cont;
        grab2->kind = N_ALT;
        grab2->body = empty; /* branch 2: the empty */
        altHead->other = grab2;
        altHead->next = cont;

        /* swap rep out of every chain that reaches it */
        for (uint32_t k = 0; k < p->arenaCount; k++) {
            ReNode* n = p->arena[k];
            if (n == altHead || n == grab2 || n == empty) continue;
            if (n->next == rep) n->next = altHead;
            if (n->body == rep) n->body = altHead;
            if (n->other == rep) n->other = altHead;
        }
        if (root == rep) root = altHead;
        /* the rep is now unreachable (branch1 owns its body) */
    }
    return root;
}

static void link_alt_tails(ReParser* p) {
    for (uint32_t i = 0; i < p->arenaCount; i++) {
        ReNode* n = p->arena[i];
        if (n->kind != N_ALT) continue;
        ReNode* cont = n->next; /* final: everything is linked by now */
        for (ReNode* alt = n; alt; alt = alt->other) {
            ReNode* tail = alt->body;
            if (!tail) continue;
            while (tail->next) tail = tail->next;
            tail->next = cont;
        }
    }
}

/* the backref total check — \N beyond the group count is a
 * loud refusal (node falls back to Annex-B octal there; the octal
 * family stays out-of-profile out). The arena walk sees every node, linked
 * or not; both compile and validate run it (the shallow probe found
 * validate missing it — the runtime ctor minted then m_fatal'd) */
static int backrefs_within_groups(ReParser* p) {
    for (uint32_t i = 0; i < p->arenaCount; i++) {
        ReNode* n = p->arena[i];
        if (n->kind == N_BACKREF && (int)n->byte > (int)p->ngroups) {
            parser_fail(p, "backreference past the group total is not "
                        "in the Mikro profile", p->len);
            return 0;
        }
    }
    return 1;
}

static ReNode* finish(ReParser* p, ReNode* root) {
    if (!backrefs_within_groups(p)) return NULL;
    ReNode* end = node_new(p);
    if (!end) return NULL;
    end->kind = N_END;
    if (root) chain(root, end);
    else root = end;
    return root;
}

static MRe* compile_impl(const char* src, size_t len, unsigned flags) {
    if (len > RE_MAX_PATTERN) return NULL;
    ReParser p = {0};
    p.s = src;
    p.len = len;
    p.ignoreCase = (flags & RE_F_ICASE) != 0;
    p.unicode = (flags & RE_F_UNICODE) != 0;
    ReNode* seq = parse_alt(&p);
    /* the whole pattern must be consumed — an unmatched trailing byte
     * (the classic unmatched ')') is a SyntaxError, not a mint */
    if (!p.err && p.pos != p.len)
        parser_fail(&p, "unmatched trailing input in pattern", p.pos);
    if (p.err) {
        arena_free(&p);
        owned_free(&p);
        return NULL;
    }
    seq = finish(&p, seq);
    if (!seq) {
        arena_free(&p);
        owned_free(&p);
        return NULL;
    }
    link_alt_tails(&p);
    seq = rewrite_optional_groups(&p, seq);
    if (!seq) {
        arena_free(&p);
        owned_free(&p);
        return NULL;
    }
    MRe* re = malloc(sizeof *re);
    if (!re) {
        arena_free(&p);
        owned_free(&p);
        return NULL;
    }
    re->root = seq;
    re->arena = p.arena; /* handoff: MRe owns the node array */
    re->arenaCount = p.arenaCount;
    re->ngroups = p.ngroups;
    re->ignoreCase = p.ignoreCase;
    re->multiline = (flags & RE_F_MULTILINE) != 0;   /*   */
    re->dotAll = (flags & RE_F_DOTALL) != 0;
    re->unicode = p.unicode;                        /*   */
    re->owned = p.owned;                            /* handoff */
    re->ownedCount = p.ownedCount;
    re->ownedCap = p.ownedCap;
    return re;
}

MRe* mre_compile(const char* src, size_t len, int ignoreCase) {
    return compile_impl(src, len, ignoreCase ? RE_F_ICASE : 0u);
}

MRe* mre_compile_flags(const char* src, size_t len, unsigned flags) {
    return compile_impl(src, len, flags);
}

void mre_free(MRe* re) {
    if (!re) return;
    for (uint32_t i = 0; i < re->arenaCount; i++) free(re->arena[i]);
    free(re->arena);
    for (uint32_t i = 0; i < re->ownedCount; i++) free(re->owned[i]);
    free(re->owned);
    free(re);
}

uint32_t mre_ngroups(const MRe* re) { return re->ngroups; }

const char* mre_validate(const char* src, size_t len, unsigned flags,
                         size_t* errAt) {
    ReParser p = {0};
    p.s = src;
    p.len = len;
    p.ignoreCase = (flags & RE_F_ICASE) != 0;
    p.unicode = (flags & RE_F_UNICODE) != 0;
    parse_alt(&p);
    if (!p.err && p.pos != p.len)
        parser_fail(&p, "unmatched trailing input in pattern", p.pos);
    if (!p.err) backrefs_within_groups(&p);
    arena_free(&p);
    owned_free(&p);
    if (p.err) {
        if (errAt) *errAt = p.errAt;
        return p.err;
    }
    return NULL;
}

/* — matcher — */

typedef struct {
    const char* str;
    size_t len;
    int ignoreCase;
    int multiline;           /*  per-line anchors */
    int dotAll;              /*  dot spans the terminators */
    int unicode;             /*  code-point atoms */
    uint32_t ngroups;
    size_t* cap;
    uint32_t capCap;
    uint32_t repDepth;       /* native recursion in rep_k — capped */
    int overflow;            /* repDepth exceeded: unwind with 0 everywhere */
} ReRun;

/* the C-stack budget for stateful repeats (rep_k recurses once per
 * iteration); past it the exec fails with -1 — the caller turns that
 * into a catchable RangeError, never a stack smash */
#define RE_REP_DEPTH_MAX 1024

/* — the UTF-16-code-unit layer —
 *
 * V8's non-unicode regex truth: every atom matches one code unit, never
 * a raw byte. On the wire (UTF-8 subjects) that means: a `.` consumes a
 * whole BMP character (2-3 bytes) but half an astral one (2 bytes), the
 * four line terminators reject (lf/CR as bytes, LS/PS as their whole
 * 3-byte sequences), and literals carry their full UTF-8 sequence so
 * repeats and anchors apply per character. Continuation bytes at a match
 * position exist only mid-astral (unit-aware atoms keep every other
 * position aligned): the remaining half is two bytes. */
static size_t unit_width(const char* s, size_t len, size_t p) {
    unsigned char b = (unsigned char)s[p];
    if (b < 0x80) return 1;               /* an ASCII unit */
    if (b >= 0xC2) {
        if (b <= 0xDF) return 2;           /* a BMP unit */
        if (b <= 0xEF) return 3;
        if (b <= 0xF4) return 2;          /* astral: the first unit of two */
    }
    /* 0x80..0xC1 at a match position: a continuation — only reachable
     * mid-astral (unit-aware atoms keep every other position aligned);
     * the remaining half is two bytes */
    if (p + 1 < len) return 2;            /* mid-astral: the second unit */
    return 1;
}

/* decode one UTF-8 sequence (len 1..4); returns 0x80 replacement on
 * malformed input — matching subjects always come from the wire
 * converter, patterns are validated loudly at parse time */
static uint32_t utf8_decode(const unsigned char* s, int blen) {
    if (blen == 1) return s[0];
    if (blen == 2) return ((uint32_t)(s[0] & 0x1F) << 6) | (s[1] & 0x3F);
    if (blen == 3) return ((uint32_t)(s[0] & 0x0F) << 12) |
                            ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F);
    return ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
           ((uint32_t)(s[2] & 0x3F) << 6) | (s[3] & 0x3F);
}

/* (the wtf-8 wire): u-mode atom width — a whole code point,
 * never half an astral one. The wire keeps surrogate units as their
 * own 3-byte sequences, so a well-formed pair at the position is
 * 6 bytes; a lone unit is 3. */
static size_t unit_width_u(const char* s, size_t len, size_t p) {
    unsigned char b = (unsigned char)s[p];
    if (b < 0x80) return 1;
    if (b >= 0xC2 && b <= 0xDF) return 2;
    if (b == 0xED && p + 5 < len) {
        /* well-formed lead/trail pair? */
        unsigned char b1 = (unsigned char)s[p + 1];
        unsigned char b2 = (unsigned char)s[p + 2];
        unsigned char b4 = (unsigned char)s[p + 4];
        unsigned char b5 = (unsigned char)s[p + 5];
        if (b1 >= 0xA0 && b1 <= 0xBB && s[p + 3] == (char)0xED &&
            b2 >= 0x80 && b2 <= 0xBF && b4 >= 0xB0 && b4 <= 0xBF && b5 >= 0x80 && b5 <= 0xBF)
            return 6;
        return 3;
    }
    if (b >= 0xE0 && b <= 0xEF) return 3;
    return 1; /* defensive: unreachable */
}

/* the canonical (lower) fold used for comparing A pattern unit against
 * a subject unit: both sides fold down, one window pair per plane */
static uint32_t cp_simple_fold(uint32_t cp) {
    if (cp >= 'A' && cp <= 'Z') return cp + 0x20;
    if (cp >= 0xC0 && cp <= 0xDE && cp != 0xD7) return cp + 0x20;       /* Latin-1 */
    if (cp >= 0x391 && cp <= 0x3A1 && cp != 0x3A2) return cp + 0x20;    /* Greek */
    if (cp >= 0x3A3 && cp <= 0x3AB) return cp + 0x20;
    if (cp >= 0x410 && cp <= 0x42F) return cp + 0x20;                   /* Cyrillic */
    return cp;
}

/* the other case in either direction (for unioning both spellings of
 * a class member under /i — the member stays whole either way) */
static uint32_t cp_other_case(uint32_t cp) {
    uint32_t lo = cp_simple_fold(cp);
    if (lo != cp) return lo;
    /* already lowercase: try the upper window (the exact -0x20 mirrors
     * of the fold tables above) */
    if (cp >= 'a' && cp <= 'z') return cp - 0x20;
    if (cp >= 0xE0 && cp <= 0xFE && cp != 0xF7) return cp - 0x20;
    if (cp >= 0x3B1 && cp <= 0x3C1 && cp != 0x3C2) return cp - 0x20;
    if (cp >= 0x3C3 && cp <= 0x3CB) return cp - 0x20;
    if (cp >= 0x430 && cp <= 0x44F) return cp - 0x20;
    return cp;
}

static int literal_matches_seq(const ReNode* n, const char* sub, size_t pos,
                              size_t len, int ignoreCase) {
    int blen = n->blen ? n->blen : 1;
    if (pos + (size_t)blen > len) return 0;
    /* escape-built literals carry only `byte` (blen 0); sequence
     * literals carry seq — read the right storage */
    if (!ignoreCase) {
        const unsigned char* p = n->blen ? n->seq : &n->byte;
        return memcmp(p, sub + pos, (size_t)blen) == 0;
    }
    const unsigned char* p = n->blen ? n->seq : &n->byte;
    uint32_t pc = cp_simple_fold(utf8_decode(p, blen));
    /* fold-compare against the same-length sequence at pos (the fold
     * windows are all 2-byte encodings; other shapes fall to the raw
     * compare below) */
    unsigned char sbuf[4];
    memcpy(sbuf, sub + pos, (size_t)blen);
    uint32_t sc = cp_simple_fold(utf8_decode(sbuf, blen));
    if (pc == sc) return 1;
    return memcmp(p, sbuf, (size_t)blen) == 0;
}


/* — the repeat-iteration capture law —
 * a capturing group inside a repeated atom re-initializes at the
 * start of each iteration: after the final rep, a group that did not
 * participate keeps no stale captures from earlier reps (probe:
 * a nested optional group yields undefined when the last rep skips it).
 * Subtree walk; repeat/look bodies and alt arms nest. */
static void re_clear_captures(ReNode* n, ReRun* r) {
    while (n) {
        if (n->kind == N_GROUP_START && n->groupOf >= 1 &&
            (uint32_t)n->groupOf <= r->ngroups) {
            r->cap[n->groupOf * 2] = SIZE_MAX;
            r->cap[n->groupOf * 2 + 1] = SIZE_MAX;
        }
        if (n->body) re_clear_captures(n->body, r);
        if (n->other) re_clear_captures(n->other, r);
        n = n->next;
    }
}

/* — the multi-outcome continuation machinery —
 * run() is continuation-passing: every arm invokes its continuation
 * with the advanced position and returns 1 when the continuation
 * matched, 0 when it did not (and this arm has no more choices).
 * That is what lets a greedy atom offer shorter extents to an
 * enclosing quantifier's backtracking. Recursion
 * depth is bounded by the atom count × RE_MAX_REPS (4096) — fine on
 * the main thread's stack. */
typedef struct ReK ReK;
struct ReK { int (*fn)(ReK* self, ReRun* r, size_t pos); };

static int run(ReNode* n, size_t pos, ReRun* r, ReK* k);
typedef struct { ReK k; size_t end; } CapK;
static int cap_k(ReK* self, ReRun* r, size_t pos) {
    (void)r;
    ((CapK*)self)->end = pos;
    return 1;
}

/* a rep whose body is stateless (no captures, no nested reps,
 * no lookarounds/backrefs) has exactly one outcome per position —
 * the ordered alternative list is deterministic. The CPS machinery
 * would otherwise nest one rep_k frame per repetition, i.e. recursion
 * depth == consumed text length — a `\p{…}+` over a 1.1M-code-point
 * subject overflowed the C stack (the property-escapes corpus).
 * Stateless reps are driven iteratively: collect the end positions,
 * then enumerate the continuation from the longest extent (greedy)
 * or the fewest reps (lazy) — identical extent semantics, bounded
 * C-stack. */
static int re_stateless(const ReNode* n) {
    while (n) {
        if (n->kind == N_REPEAT || n->kind == N_GROUP_START ||
            n->kind == N_GROUP_END || n->kind == N_LOOK ||
            n->kind == N_BACKREF)
            return 0;
        if (n->body && !re_stateless(n->body)) return 0;
        if (n->other && !re_stateless(n->other)) return 0;
        n = n->next;
    }
    return 1;
}

typedef struct {
    ReK k;
    const ReNode* rep;      /* the N_REPEAT node */
    ReK* outer;             /* the continuation for after the reps */
    uint32_t reps;          /* reps completed when this frame was entered */
    size_t start;           /* the position where this rep began */
    size_t pre[2 * (RE_MAX_GROUPS + 1)];   /* caps before the body ran —
                             * a zero-length rep with the minimum already
                             * satisfied is discarded (captures roll back),
                             * per V8's zero-length-rep clause */
} RepK;
static int rep_k(ReK* self, ReRun* r, size_t end) {
    RepK* f = (RepK*)self;
    const ReNode* n = f->rep;
    uint32_t reps = f->reps + 1;
    uint32_t i, ng = 2 * (r->ngroups + 1);
    /* the C-stack budget: stateful reps recurse once per iteration —
     * past RE_REP_DEPTH_MAX the exec fails loudly instead of smashing
     * the stack (the face maps -1 to a catchable RangeError) */
    if (r->repDepth >= RE_REP_DEPTH_MAX) { r->overflow = 1; return 0; }
    r->repDepth++;
    /* stateful reps (a body with captures/nested reps/lookarounds) keep
     * the documented capacity ceiling — recursion depth on the C stack */
    uint32_t repmax = n->max < 0 ? RE_MAX_REPEAT : (uint32_t)n->max;
    /* the zero-length clause: if this rep consumed nothing and the
     * minimum was already satisfied by earlier reps, the iteration
     * never happened — captures roll back, the subtree fails, and the
     * enclosing frame's continuation (if any) is tried there. */
    if (end == f->start && (uint32_t)(reps - 1) >= (uint32_t)n->min) {
        for (i = 0; i < ng; i++) r->cap[i] = f->pre[i];
        r->repDepth--;
        return 0;
    }
    size_t saved[2 * (RE_MAX_GROUPS + 1)];
    /* grow-first (greedy) / continuation-first (lazy) — the spec's
     * RepeatMatcher order, which is also node/irregexp's order. A
     * failed grow or continuation hands control back into the body's
     * completion path, so inner quantifiers offer shorter extents.
     * Classic backtracking explores fewer alternatives than a naive
     * count-descending enumeration (a split whose pieces never fail
     * to grow is never seen) — and it is byte-identical to node. */
    if (!n->lazy) {
        if (reps < repmax && (end > f->start || reps < (uint32_t)n->min)) {
            RepK g;
            for (i = 0; i < ng; i++) saved[i] = r->cap[i];
            g.k.fn = rep_k; g.rep = n; g.outer = f->outer;
            g.reps = reps; g.start = end;
            for (i = 0; i < ng; i++) g.pre[i] = saved[i];
            re_clear_captures(n->body, r);
            if (run(n->body, end, r, &g.k)) { r->repDepth--; return 1; }
            for (i = 0; i < ng; i++) r->cap[i] = saved[i];
        }
        if ((uint32_t)reps >= (uint32_t)n->min) {
            for (i = 0; i < ng; i++) saved[i] = r->cap[i];
            if (run(n->next, end, r, f->outer)) { r->repDepth--; return 1; }
            for (i = 0; i < ng; i++) r->cap[i] = saved[i];
        }
    } else {
        /* lazy: the continuation first, a further rep second */
        if ((uint32_t)reps >= (uint32_t)n->min) {
            for (i = 0; i < ng; i++) saved[i] = r->cap[i];
            if (run(n->next, end, r, f->outer)) { r->repDepth--; return 1; }
            for (i = 0; i < ng; i++) r->cap[i] = saved[i];
        }
        if (reps < repmax && (end > f->start || reps < (uint32_t)n->min)) {
            RepK g;
            for (i = 0; i < ng; i++) saved[i] = r->cap[i];
            g.k.fn = rep_k; g.rep = n; g.outer = f->outer;
            g.reps = reps; g.start = end;
            for (i = 0; i < ng; i++) g.pre[i] = saved[i];
            re_clear_captures(n->body, r);
            if (run(n->body, end, r, &g.k)) { r->repDepth--; return 1; }
            for (i = 0; i < ng; i++) r->cap[i] = saved[i];
        }
    }
    r->repDepth--;
    return 0;
}

static int run(ReNode* n, size_t pos, ReRun* r, ReK* k) {
    uint32_t ng = 2 * (r->ngroups + 1);
    if (r->overflow) return 0; /* the budget is spent: unwind fast */
    if (!n) return k->fn(k, r, pos); /* tolerated: branch/repeat tails */
    switch (n->kind) {
        case N_END:
            return k->fn(k, r, pos);
        case N_LITERAL: {
            if (r->unicode) {
                /* compare code points; under /iu both
                 * sides fold through the C/S fold table (the
                 * spec's Canonicalize) — byte lengths may differ
                 * (KELVIN folds to k), so never byte-compare */
                size_t width = 0;
                uint32_t scp = rx_cp_at(r->str, r->len, pos, &width);
                uint32_t pcp = n->cp;
                if (r->ignoreCase) {
                    scp = rx_fold(scp);
                    pcp = rx_fold(pcp);
                }
                if (pos + width > r->len || scp != pcp)
                    return 0;
                return run(n->next, pos + width, r, k);
            }
            int blen = n->blen ? n->blen : 1;
            if (literal_matches_seq(n, r->str, pos, r->len, r->ignoreCase))
                return run(n->next, pos + (size_t)blen, r, k);
            return 0;
        }
        case N_DOT: {
            if (pos >= r->len) return 0;
            unsigned char b = (unsigned char)r->str[pos];
            if (!r->dotAll) {              /*  /s spans them */
                if (b == '\n' || b == '\r') return 0;   /* lf/CR */
                if (b == 0xE2 && pos + 2 < r->len &&            /* LS/PS */
                    (unsigned char)r->str[pos + 1] == 0x80 &&
                    ((unsigned char)r->str[pos + 2] == 0xA8 ||
                     (unsigned char)r->str[pos + 2] == 0xA9))
                    return 0;
            }
            pos += r->unicode ? unit_width_u(r->str, r->len, pos)
                              : unit_width(r->str, r->len, pos);
            return run(n->next, pos, r, k);
        }
        case N_CLASS: {
            if (pos >= r->len) return 0;
            if (n->cpRanges && !r->unicode) {
                /* range-baked members ([\s] etc.) match per
                 * wtf-8 unit — decode it and binary-search. A miss
                 * falls through to the byte test (mixed classes keep
                 * their literal byte members there); a miss with no
                 * byte members cannot match. */
                size_t wu = unit_width(r->str, r->len, pos);
                int in = 0;
                if (pos + wu <= r->len) {
                    uint32_t cp = utf8_decode((const unsigned char*)
                        r->str + pos, (int)wu);
                    uint32_t lo = 0, hi = n->cpRangeCount;
                    while (lo < hi) {
                        uint32_t mid = (lo + hi) >> 1;
                        uint32_t a = n->cpRanges[2*mid], b = n->cpRanges[2*mid+1];
                        if (cp < a) hi = mid;
                        else if (cp > b) lo = mid + 1;
                        else { in = 1; break; }
                    }
                }
                if (in) return run(n->next, pos + wu, r, k);
                if (!bits_any(n->bits)) return 0;
                /* else: fall through to the byte test */
            }
            if (r->unicode) {
                /* membership over the sorted range list
                 * (whole code points; the negation was folded into
                 * the ranges at parse time — and the subject folds
                 * here too, so both sides meet in Canonicalize) */
                size_t w = 0;
                uint32_t cp = rx_cp_at(r->str, r->len, pos, &w);
                if (r->ignoreCase) cp = rx_fold(cp);
                uint32_t lo = 0, hi = n->cpRangeCount;
                int in = 0;
                while (lo < hi) {
                    uint32_t mid = (lo + hi) >> 1;
                    uint32_t a = n->cpRanges[2*mid], b = n->cpRanges[2*mid+1];
                    if (cp < a) hi = mid;
                    else if (cp > b) lo = mid + 1;
                    else { in = 1; break; }
                }
                if (!in) return 0;
                return run(n->next, pos + w, r, k);
            }
            size_t w = unit_width(r->str, r->len, pos);
            if (pos + w > r->len) return 0;
            /* one code unit of membership: positive classes need
             * every byte of the unit in the set (a whole literal
             * character was unioned byte-by-byte), negated classes
             * need none — matching V8's per-unit class truth */
            if (!bits_any(n->bits)) {
                /* no byte members: an empty positive class matches
                 * nothing ([] law); an empty negated class everyone */
                if (n->negated) return run(n->next, pos + w, r, k);
                return 0;
            }
            int allIn = 1, anyIn = 0;
            for (size_t q = 0; q < w; q++) {
                int m = bit_test(n->bits, (unsigned char)r->str[pos + q]);
                if (!m) allIn = 0;
                if (m) anyIn = 1;
            }
            int ok = n->negated ? !anyIn : allIn;
            if (!ok) return 0;
            return run(n->next, pos + w, r, k);
        }
        case N_PROP: {
            /* \p{…}/\P{…} — membership through the
             * generated tables (rx_prop_tab over rx_ranges_pool) */
            if (pos >= r->len) return 0;
            size_t w = 0;
            uint32_t cp = rx_cp_at(r->str, r->len, pos, &w);
            int member = rx_prop_contains(n->cp, cp);
            if (n->negated) member = !member;
            if (!member) return 0;
            return run(n->next, pos + w, r, k);
        }
        case N_ANCHOR_S:
            /* /m anchors at every line head — after lf, CR
             * or the LS/PS pair — per V8's code-unit truth */
            if (pos != 0) {
                if (!r->multiline) return 0;
                unsigned char prev = (unsigned char)r->str[pos - 1];
                if (prev != '\n' && prev != '\r') {
                    /* LS/PS end with 0xA8/0xA9: 0x80-prefixed pairs */
                    if (pos >= 3 && prev >= 0xA8 && prev <= 0xA9 &&
                        (unsigned char)r->str[pos - 2] == 0x80 &&
                        (unsigned char)r->str[pos - 3] == 0xE2) {
                        /* a line head after LS/PS */
                    } else {
                        return 0;
                    }
                }
            }
            return run(n->next, pos, r, k);
        case N_ANCHOR_E:
            /* /m anchors before every line tail */
            if (pos != r->len) {
                if (!r->multiline) return 0;
                unsigned char cur = (unsigned char)r->str[pos];
                if (cur != '\n' && cur != '\r') {
                    if (cur == 0xE2 && pos + 2 < r->len &&
                        (unsigned char)r->str[pos + 1] == 0x80 &&
                        ((unsigned char)r->str[pos + 2] == 0xA8 ||
                         (unsigned char)r->str[pos + 2] == 0xA9)) {
                        /* before LS/PS */
                    } else {
                        return 0;
                    }
                }
            }
            return run(n->next, pos, r, k);
        case N_BOUNDARY: {
            int before = pos > 0 && is_word_byte((unsigned char)r->str[pos - 1]);
            int after = pos < r->len && is_word_byte((unsigned char)r->str[pos]);
            if (before == after) return 0;
            return run(n->next, pos, r, k);
        }
        case N_NOT_BOUNDARY: {
            int before = pos > 0 && is_word_byte((unsigned char)r->str[pos - 1]);
            int after = pos < r->len && is_word_byte((unsigned char)r->str[pos]);
            if (before != after) return 0;
            return run(n->next, pos, r, k);
        }
        case N_GROUP_START:
            if (n->groupOf >= 1 && (uint32_t)n->groupOf <= r->ngroups)
                r->cap[n->groupOf * 2] = pos;
            return run(n->next, pos, r, k);
        case N_GROUP_END:
            if (n->groupOf >= 1 && (uint32_t)n->groupOf <= r->ngroups)
                r->cap[n->groupOf * 2 + 1] = pos;
            return run(n->next, pos, r, k);
        case N_LOOK: {
            /* zero-width, atomic (spec 22.1.2.8 — "only the
             * first one is tried"): the body runs under a sealed
             * CapK continuation, so its complete enumeration produces
             * exactly one outcome (the first). The outer continuation
             * is dispatched once — its failure never re-enters the
             * body's alternatives (own-atom law). Captures written
             * inside persist; a failed positive body or a
             * matched negative body restores the pre-look state. */
            CapK done;
            uint32_t j;
            size_t saved[2 * (RE_MAX_GROUPS + 1)];
            for (j = 0; j < ng; j++) saved[j] = r->cap[j];
            done.k.fn = cap_k; done.end = pos;
            if (!run(n->body, pos, r, &done.k)) {
                for (j = 0; j < ng; j++) r->cap[j] = saved[j];
                if (n->min) return run(n->next, pos, r, k);  /* negative passed */
                return 0;                                    /* positive failed */
            }
            if (n->min) {
                for (j = 0; j < ng; j++) r->cap[j] = saved[j];
                return 0;                                    /* negative, body matched */
            }
            return run(n->next, pos, r, k);
        }
        case N_BACKREF: {
            /* byte = group. V8's non-unicode law (probed,
             * both directions): an unset capture or an empty one
             * makes the backref consume nothing — only /u retains
             * the assertion-fail, and u stays out-of-profile out. The
             * non-zero cases compare the captured span, folding
             * per code unit under /i */
            int g = n->byte;
            size_t a = r->cap[2 * g], b = r->cap[2 * g + 1];
            if (a == SIZE_MAX || b == SIZE_MAX || a == b)
                return run(n->next, pos, r, k);
            size_t w = b - a;
            if (pos + w > r->len) return 0;
            if (!r->ignoreCase) {
                if (memcmp(r->str + a, r->str + pos, w) != 0) return 0;
            } else if (r->unicode) {
                /* fold-compare code point by code point — the fold
                 * table is plane-wide under u */
                size_t pa = a, pb = pos;
                while (pa < b) {
                    size_t wa = 0, wb = 0;
                    uint32_t ca = rx_cp_at(r->str, b, pa, &wa);
                    uint32_t cb = rx_cp_at(r->str, pos + w, pb, &wb);
                    if (rx_fold(ca) != rx_fold(cb)) return 0;
                    pa += wa;
                    pb += wb;
                }
                if (pb != pos + w) return 0; /* unit drift */
            } else {
                /* fold-compare unit by unit, the literal law */
                size_t pa = a, pb = pos;
                while (pa < b) {
                    size_t wa = unit_width(r->str, r->len, pa);
                    size_t wb = unit_width(r->str, r->len, pb);
                    if (wa != wb) return 0;
                    if (cp_simple_fold(utf8_decode(
                            (const unsigned char*)r->str + pa, (int)wa)) !=
                        cp_simple_fold(utf8_decode(
                            (const unsigned char*)r->str + pb, (int)wb)))
                        return 0;
                    pa += wa;
                    pb += wb;
                }
                if (pb != pos + w) return 0; /* unit drift */
            }
            return run(n->next, pos + w, r, k);
        }
        case N_EMPTY:
            return run(n->next, pos, r, k);
        case N_ALT: {
            size_t saved[2 * (RE_MAX_GROUPS + 1)];
            uint32_t j;
            for (j = 0; j < ng; j++) saved[j] = r->cap[j];
            for (ReNode* alt = n; alt; alt = alt->other) {
                for (j = 0; j < ng; j++) r->cap[j] = saved[j];
                if (run(alt->body, pos, r, k)) return 1;
            }
            return 0;
        }
        case N_REPEAT: {
            uint32_t j;
            size_t saved[2 * (RE_MAX_GROUPS + 1)];
            /* the stateless-body rep — iterative driver;
             * recursion would otherwise nest one rep_k frame per
             * repetition (a \p{…}+ over ~1.1M code points overflowed
             * the C stack). Extent semantics match the CPS path:
             * greedy enumerates from the longest extent, lazy from
             * the fewest reps (both min..max), the zero-width clause
             * discards reps after the minimum like the CPS arm. */
            if (n->body && re_stateless(n->body)) {
                CapK ck;
                size_t* poss = NULL;
                uint32_t count = 0, capN = 0;
                uint32_t min = (uint32_t)n->min, max = (uint32_t)n->max;
                size_t cur = pos;
                for (;;) {
                    size_t nxt;
                    ck.k.fn = cap_k;
                    if (run(n->body, cur, r, &ck.k)) nxt = ck.end;
                    else nxt = SIZE_MAX;
                    if (nxt == SIZE_MAX) break;
                    if (nxt == cur && count >= min) break; /* zero-width beyond min = discarded */
                    if (capN == count) {
                        capN = capN ? capN * 2 : 64;
                        size_t* np = realloc(poss, (size_t)capN * sizeof *np);
                        if (!np) { free(poss); return 0; }
                        poss = np;
                    }
                    poss[count++] = nxt;
                    cur = nxt;
                    if (count >= max) break;
                }
                if ((uint32_t)count < min) {
                    free(poss); /* can't reach the minimum — no match */
                    return 0;
                }
                int64_t t0 = n->lazy ? (int64_t)min : (int64_t)count;
                int64_t t1 = n->lazy ? (int64_t)count : (int64_t)min;
                for (int64_t t = t0;; n->lazy ? t++ : t--) {
                    size_t endpos = t > 0 ? poss[t - 1] : pos;
                    for (j = 0; j < ng; j++) saved[j] = r->cap[j];
                    if (run(n->next, endpos, r, k)) { free(poss); return 1; }
                    for (j = 0; j < ng; j++) r->cap[j] = saved[j];
                    if (t == t1) break;
                }
                free(poss);
                return 0;
            }
            /* lazy with min == 0: the zero-piece option comes first
             * (the lazy law — fewer reps is always preferred); the
             * body's own extent is offered only if that fails. */
            if (n->lazy && (uint32_t)n->min == 0) {
                for (j = 0; j < ng; j++) saved[j] = r->cap[j];
                if (run(n->next, pos, r, k)) return 1;
                for (j = 0; j < ng; j++) r->cap[j] = saved[j];
            }
            /* grow-first enumeration via rep_k; the initial body run
             * wrapped in a snapshot — a failed rep must not leak its
             * group writes into the zero-piece continuation. */
            RepK g;
            for (j = 0; j < ng; j++) saved[j] = r->cap[j];
            g.k.fn = rep_k; g.rep = n; g.outer = k;
            g.reps = 0; g.start = pos;
            for (j = 0; j < ng; j++) g.pre[j] = saved[j];
            re_clear_captures(n->body, r);
            if (run(n->body, pos, r, &g.k)) return 1;
            for (j = 0; j < ng; j++) r->cap[j] = saved[j];
            /* min == 0 and the body failed: zero reps is an option */
            if ((uint32_t)n->min == 0) {
                size_t saved[2 * (RE_MAX_GROUPS + 1)];
                for (j = 0; j < ng; j++) saved[j] = r->cap[j];
                if (run(n->next, pos, r, k)) return 1;
                for (j = 0; j < ng; j++) r->cap[j] = saved[j];
            }
            return 0;
        }
    }
    return 0; /* unreachable */
}

int mre_exec_from(const MRe* re, const char* str, size_t len, size_t from,
                  size_t* cap, uint32_t capCap) {
    (void)capCap;
    ReRun r = {str, len, re->ignoreCase, re->multiline, re->dotAll,
               re->unicode, re->ngroups, cap, capCap, 0, 0};
    size_t off = from;
    while (off <= len) {
        for (uint32_t i = 0; i < 2 * (r.ngroups + 1); i++) cap[i] = SIZE_MAX;
        CapK done;
        done.k.fn = cap_k; done.end = off;
        if (run(re->root, off, &r, &done.k)) {
            cap[0] = off;   /* group 0: the whole match */
            cap[1] = done.end;
            return 1;
        }
        /* the ^-root fast path: without /m the only try is position 0;
         * with /m every line head is a try (the try loop's next hop
         * lands there by unit width — the LS/PS heads included) */
        if (re->root && re->root->kind == N_ANCHOR_S && !re->multiline) break;
        /* match attempts begin at code-point boundaries in u mode,
         * code-unit boundaries elsewhere — never mid-character (V8 truth) */
        if (re->unicode)
            off += (off < len) ? unit_width_u(str, len, off) : 1;
        else
            off += (off < len) ? unit_width(str, len, off) : 1;
        if (r.overflow) return -1;
    }
    return r.overflow ? -1 : 0;
}

int mre_exec_at(const MRe* re, const char* str, size_t len, size_t at,
                size_t* cap, uint32_t capCap) {
    /* the sticky arm — exactly one try at `at`, never a scan
     * (the y-flag law: a miss resets the face's lastIndex to 0) */
    ReRun r = {str, len, re->ignoreCase, re->multiline, re->dotAll,
               re->unicode, re->ngroups, cap, capCap, 0, 0};
    size_t off = at;
    if (off > len) return 0;
    for (uint32_t i = 0; i < 2 * (r.ngroups + 1); i++) cap[i] = SIZE_MAX;
    CapK done;
    done.k.fn = cap_k; done.end = off;
    if (run(re->root, off, &r, &done.k)) {
        cap[0] = off;
        cap[1] = done.end;
        return 1;
    }
    return r.overflow ? -1 : 0;
}

int mre_exec(const MRe* re, const char* str, size_t len, size_t* cap,
             uint32_t capCap) {
    return mre_exec_from(re, str, len, 0, cap, capCap);
}
