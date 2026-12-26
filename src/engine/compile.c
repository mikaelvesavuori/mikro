/*
 * Compiler — statements to bytecode: declarations, functions, closures,
 * classes, patterns, control flow, and the reserve/flush region model.
 *
 * Locals are stack slots, absolute within a frame (frame-relative
 * addressing: GET_LOCAL is base+slot); the program grammar is:
 *
 * program := statement* // function declarations hoist
 * statement := block | declaration | fnDecl | if | while | return | exprStmt | ';'
 * fnDecl := 'function' id '(' params? ')' '{' statement* '}'
 * // hoisted to enclosing scope
 * // instantiation; textual
 * // position is a no-op
 * return := 'return' expr? ';'?
 *
 * closures (Lua discipline, the same machinery the resumable frames use):
 * - functions captured from an enclosing scope become upvalue descriptors
 * resolved at compile time, chained transitively across nesting depth
 * - at runtime OP_CLOSURE binds cells for each descriptor; an open cell
 * points at the stack slot of the creating frame, so mutation is shared
 * - when a frame returns, its captured-open cells close (value copied into
 * the cell), which keeps returned closures alive and correct
 *
 * hoisting is a token prescan over a copy of the lexer: function
 * declarations are block-scoped (strict mode) and instantiated at scope
 * entry, so they are callable before their textual position and mutually
 * recursive.
 *
 * invariant (unchanged): at statement boundaries, stack depth == base +
 * declared-local count. return is exempt and restores sp wholesale.
 */
#include "compile.h"
#include "lex.h"
#include "host.h"
/* m_module_index_n declared locally — compile.c needs no runtime
 * includes (the layering law; canonical prototype in modules.h) */
int m_module_index_n(const char* bytes, uint32_t len);
#include "regex.h"
#include "value.h"
#include <stdarg.h>
#include "compile-internal.h" /* the classes tier's faces */

/* fwd: the name-inference family (spec IsAnonymousFunctionDefinition +
 * SetFunctionName / NamedEvaluation) — defined with the pattern helpers
 * below, used across the emitters */
struct Compiler;
int is_anonymous_fn_def_at(struct Compiler* c, size_t pos);
void emit_infer_fn_name_top(struct Compiler* c, size_t rhsPos,
                                   const char* nameText, uint32_t poolIdx);






/* — token plumbing — */

/* forward: defined with the loop machinery below parse_continue */
static void patch_conts(Compiler* c, LoopCtx* ctx, uint32_t target);

Token tok(Compiler* c, int k) {
    while (c->tcount <= k) {
        uint32_t li = (uint32_t)c->tcount;
        (void)li;
        c->buf[c->tcount] = lex_next(&c->lx);
        c->lastEnd[c->tcount] = c->lx.pos; /* end just past the new token */
        c->tcount++;
    }
    return c->buf[k];
}

Token adv(Compiler* c) {
    Token t = tok(c, 0);
    size_t e = c->lastEnd[0];
    for (int i = 1; i < c->tcount; i++) {
        c->buf[i - 1] = c->buf[i];
        c->lastEnd[i - 1] = c->lastEnd[i];
    }
    c->tcount--;
    c->lastConsumed = e;
    return t;
}

/* — program plumbing — */

/* emit into the current unit */
uint32_t emit(Compiler* c, uint8_t op, uint32_t a, uint32_t b) {
    Program* u = c->unit;
    u->code = realloc(u->code, sizeof(Instr) * (size_t)(u->codeCount + 1));
    if (!u->code) m_fatal("out of memory");
    u->code[u->codeCount++] = (Instr){op, a, b};
    return u->codeCount - 1;
}

void patch_jump(Compiler* c, uint32_t idx) {
    c->unit->code[idx].a = c->unit->codeCount;
}

uint32_t pool_add(Compiler* c, MValue v) {
    Program* u = c->unit;
    u->pool = realloc(u->pool, sizeof(MValue) * (size_t)(u->poolCount + 1));
    if (!u->pool) m_fatal("out of memory");
    u->pool[u->poolCount] = v;
    return u->poolCount++;
}

char* xstrdup(const char* s) {
    size_t n = strlen(s);
    char* p = malloc(n + 1);
    if (!p) m_fatal("out of memory");
    memcpy(p, s, n + 1);
    return p;
}

__attribute__((noreturn, format(printf, 2, 3)))
void cerror(size_t pos, const char* fmt, ...) {
    va_list ap;
    fprintf(stderr, "mikro: %zu: ", pos);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
    exit(1);
}

/* — scoping — */

Binding* find_binding(Compiler* c, const char* name) {
    for (int64_t i = (int64_t)c->localCount - 1; i >= 0; i--)
        if (c->locals[i].name && strcmp(c->locals[i].name, name) == 0) {
            /* `arguments` resolved in this function: remember so
             * call_function materializes the object at frame setup.
             * resolve_upvalue calls this on the owning compiler, so an
             * arrow two levels down still marks the right def. */
            if (name[0] == 'a' && strcmp(name, "arguments") == 0)
                c->prog->functions[c->defIdx].usesArgs = 1;
            return &c->locals[i];
        }
    return NULL;
}

/* nearest enclosing table hit — null outside a class or when undeclared */
const PrivDef* find_priv(Compiler* c, const char* name) {
    for (const PrivTable* t = c->privTable; t; t = t->parent)
        for (uint32_t i = 0; i < t->count; i++)
            if (strcmp(t->entries[i].name, name) == 0) return &t->entries[i];
    return NULL;
}
/* the current table only (the scanner's duplicate accounting) */
static int find_priv_local(PrivTable* t, const char* name) {
    for (uint32_t i = 0; i < t->count; i++)
        if (strcmp(t->entries[i].name, name) == 0) return (int)i;
    return -1;
}

/* pre-scan a class body's source region for private declaration sites
 * (top-level member positions only: depth 1, paren/bracket 0) and give
 * each a program-global id in source order. A `get #x()` + `set #x(v)`
 * pair is one declaration site with two halves — the pair is legal;
 * every other repeat is `Identifier '#x' has already been declared`
 * (V8's exact text). */
#define PRIV_SEEN_REGULAR 1u
#define PRIV_SEEN_GET 2u
#define PRIV_SEEN_SET 4u
void scan_class_privates(Compiler* c, size_t bodyPos) {
    Lexer scanLx;
    lex_init(&scanLx, c->lx.src, c->lx.len);
    scanLx.pos = bodyPos;
    int depth = 0, paren = 0, bracket = 0;
    /* member-start tracking: a `#name` at depth 1/paren 0/bracket 0 is a
     * private declaration only where a member may begin; anywhere else it
     * is a use (`this.#x in o`, an initializer's nested arrow, ...). A
     * member may begin: right after ';' / '{' / '}', after a member-start
     * prefix keyword (static/get/set/async chains), or after an ASI line
     * break following any value-ending token (t.nlb). */
    int prevMemberStart = 1; /* the class '{' opens member position */
    int prevValueEnd = 0;
    int prevIsPrefix = 0;
    TokenType prevType = TOK_LBRACE;
    char prevKw[4] = ""; /* "get" or "set" when the previous token was a real accessor prefix */
    for (;;) {
        Token t = lex_next(&scanLx);
        if (t.type == TOK_ERROR || t.type == TOK_EOF) break;
        int thisKw = 0; /* 1 get, 2 set */
        /* this token's member-start: may a member begin here? */
        int memberStart;
        if (prevType == TOK_SEMI || prevType == TOK_LBRACE || prevType == TOK_RBRACE)
            memberStart = 1;
        else if (prevIsPrefix && prevMemberStart)
            memberStart = 1;
        else if (t.nlb && prevValueEnd)
            memberStart = 1;
        else
            memberStart = 0;
        int valueEnd = t.type == TOK_ID || t.type == TOK_NUMBER ||
                       t.type == TOK_STRING || t.type == TOK_REGEX ||
                       t.type == TOK_TPL_END || t.type == TOK_RPAREN ||
                       t.type == TOK_RBRACKET || t.type == TOK_RBRACE ||
                       t.type == TOK_PNAME || t.type == TOK_PLUSPLUS ||
                       t.type == TOK_MINUSMINUS;
        int isPrefix = 0;
        if (depth == 1 && paren == 0 && bracket == 0 && memberStart) {
            if (t.type == TOK_STAR) isPrefix = 1; /* generator member: *#m() */
            else if (t.type == TOK_ID)
                isPrefix = (strcmp(t.id, "static") == 0 ||
                            strcmp(t.id, "get") == 0 ||
                            strcmp(t.id, "set") == 0 ||
                            strcmp(t.id, "async") == 0);
        }
        if (t.type == TOK_LBRACE) { depth++; }
        else if (t.type == TOK_RBRACE) {
            depth--;
            free(t.id);
            if (depth <= 0) break;
            memberStart = 1; /* a member may follow a member's closing brace */
            prevIsPrefix = 0; prevValueEnd = 0;
            strcpy(prevKw, "");
            prevType = TOK_RBRACE;
            prevMemberStart = 1;
            continue;
        }
        else if (t.type == TOK_LPAREN) { paren++; }
        else if (t.type == TOK_RPAREN) { paren--; }
        else if (t.type == TOK_LBRACKET) { bracket++; }
        else if (t.type == TOK_RBRACKET) { bracket--; }
        else if (t.type == TOK_PNAME && depth == 1 && paren == 0 &&
                 bracket == 0 && memberStart) {
            uint32_t bit = *prevKw == 'g' ? PRIV_SEEN_GET
                         : *prevKw == 's' ? PRIV_SEEN_SET
                                          : PRIV_SEEN_REGULAR;
            PrivTable* tab = c->privTable;
            int dupHit = find_priv_local(tab, t.id);
            if (dupHit >= 0) {
                uint32_t seen = tab->entries[dupHit].kindSeen;
                int dup = bit == PRIV_SEEN_REGULAR
                    || (bit == PRIV_SEEN_GET &&
                        (seen & (PRIV_SEEN_REGULAR | PRIV_SEEN_GET)))
                    || (bit == PRIV_SEEN_SET &&
                        (seen & (PRIV_SEEN_REGULAR | PRIV_SEEN_SET)));
                if (dup)
                    cerror(t.pos,
                           "SyntaxError: Identifier '%s' has already been "
                           "declared", t.id);
                tab->entries[dupHit].kindSeen |= bit;
                free(t.id);
                *prevKw = 0;
                prevIsPrefix = 0; prevValueEnd = 1; /* a name is value-ending */
                prevType = TOK_PNAME;
                prevMemberStart = memberStart;
                continue;
            }
            tab->count++;
            tab->entries = realloc(tab->entries, sizeof(PrivDef) * tab->count);
            if (!tab->entries) m_fatal("out of memory");
            tab->entries[tab->count - 1].name = t.id; /* ownership passes */
            tab->entries[tab->count - 1].id = ++c->prog->privIdCounter;
            tab->entries[tab->count - 1].kindSeen = bit;
            *prevKw = 0;
            prevIsPrefix = 0; prevValueEnd = 1; /* a name is value-ending */
            prevType = TOK_PNAME;
            prevMemberStart = 0; /* after a member's name comes `=` / `(` / ... */
            continue;
        }
        else if (t.type == TOK_ID && depth == 1 && paren == 0 &&
                 bracket == 0 && memberStart && isPrefix) {
            if (strcmp(t.id, "get") == 0) { strcpy(prevKw, "get"); thisKw = 1; }
            else if (strcmp(t.id, "set") == 0) { strcpy(prevKw, "set"); thisKw = 2; }
        }
        if (thisKw) { /* keep prevKw; else it dies here */ }
        else if (!(t.type == TOK_ID && memberStart && (strcmp(t.id, "get") == 0 || strcmp(t.id, "set") == 0))) strcpy(prevKw, "");
        free(t.id);
        prevType = t.type;
        prevMemberStart = memberStart;
        prevValueEnd = valueEnd;
        prevIsPrefix = isPrefix;
    }
}

Binding* find_binding_in_scope(Compiler* c, const char* name) {
    uint32_t entry = c->scope ? c->scope->entry : 0;
    for (int64_t i = (int64_t)c->localCount - 1; i >= entry; i--)
        if (c->locals[i].name && strcmp(c->locals[i].name, name) == 0) return &c->locals[i];
    return NULL;
}

/* resolve `name` through the enclosing-scope chain and report whether
 * any level holds it as a const — the compile-time const-writes law
 * applies through the whole chain, not just the local table:
 * `const c = ...; function f() { c = 3; }` refuses at f's compile too */
/* Returns 0 = not const, 1 = user const (the compile-time
 * refusal), 2 = engine-minted class-name binding (immutability is a
 * runtime TypeError — spec PutValue order) */
int const_through_chain(Compiler* c, const char* name) {
    for (Compiler* e = c->enclosing; e; e = e->enclosing) {
        Binding* b = find_binding(e, name);
        if (b) return b->isClassName ? 2 : (b->isConst ? 1 : 0);
    }
    return 0;
}

void declare_binding(Compiler* c, size_t pos, char* name, int isConst,
                            int isVar) {
    uint32_t entry = c->scope ? c->scope->entry : 0;
    for (uint32_t i = entry; i < c->localCount; i++)
        if (i != c->selfSlot && c->locals[i].name &&
            strcmp(c->locals[i].name, name) == 0)
            cerror(pos, "SyntaxError: Identifier '%s' has already been declared", name);
    if (c->localCount >= LOCALS_MAX) m_fatal("too many locals in one function (profile bound)");
    c->locals[c->localCount] = (Binding){name, c->localCount, isConst, isVar, 0};
    c->localCount++; /* any value already at the top of the stack is this slot */
}

void begin_scope(Compiler* c) {
    CScope* s = malloc(sizeof(CScope));
    if (!s) m_fatal("out of memory");
    s->parent = c->scope;
    s->entry = c->localCount;
    c->scope = s;
}

static void end_scope(Compiler* c) {
    CScope* s = c->scope;
    uint32_t pop = c->localCount - s->entry;
    for (uint32_t i = s->entry; i < c->localCount; i++) free(c->locals[i].name);
    c->localCount = s->entry;
    if (pop) emit(c, OP_POP_N, pop, 0);
    c->scope = s->parent;
    free(s);
}

/* — upvalues — */

static int add_upvalue(Compiler* f, uint8_t isLocal, uint32_t index, const char* name) {
    FnDef* def = &f->prog->functions[f->defIdx]; /* fresh: array may have moved */
    for (uint32_t i = 0; i < def->nUp; i++)
        if (def->up[i].isLocal == isLocal && def->up[i].index == index) return (int)i;
    def->up = realloc(def->up, sizeof(UpvalueDesc) * (size_t)(def->nUp + 1));
    if (!def->up) m_fatal("out of memory");
    def->up[def->nUp++] = (UpvalueDesc){isLocal, index, xstrdup(name)};
    return (int)(def->nUp - 1);
}

/* Resolve `name` as an upvalue of function f, walking the enclosing chain.
 * Returns the upvalue index in f, or -1. */
int resolve_upvalue(Compiler* f, const char* name) {
    if (!f->enclosing) return -1;
    Compiler* e = f->enclosing;
    Binding* b = find_binding(e, name);
    if (b) return add_upvalue(f, 1, b->slot, name);
    int up = resolve_upvalue(e, name);
    if (up >= 0) return add_upvalue(f, 0, (uint32_t)up, name);
    return -1;
}

/* — keywords — */

int is_reserved(const char* s) {
    static const char* const kws[] = {"let",       "const", "var",    "if",
                                      "else",      "while",  "true",   "false",
                                      "null",      "undefined", "function",
                                      "return",    "this", "break", "continue",
                                      "for",       "typeof", "delete", "do", "switch",
                                      "case",      "default", "new", "class",
                                      "extends",   "super", "instanceof", "try",
                                      "catch",     "finally", "throw", "void",
                                      /* the strict-mode reserved set (mikro is a
                                       * strict-universe runtime — node rejects these
                                       * in the same positions): the strict
                                       * FutureReservedWords + eval + arguments +
                                       * await/yield (module grammar) */
                                      "implements", "interface", "package",
                                      "private",   "protected", "public",
                                      "static",    "yield",     "await",
                                      "eval",      "arguments",
                                      /* the module-grammar keywords —
                                       * mikro is a module-universe
                                       * runtime — plus the always-
                                       * reserved enum/debugger/with/in */
                                      "import",    "export",    "debugger",
                                      "enum",      "with",      "in", NULL};
    for (int i = 0; kws[i]; i++)
        if (strcmp(s, kws[i]) == 0) return 1;
    return 0;
}

static int is_decl_keyword(const char* s) {
    return strcmp(s, "let") == 0 || strcmp(s, "const") == 0 || strcmp(s, "var") == 0;
}

static int is_read_reserved(const char* s) {
    /* eval and arguments are ordinary identifiers as reads (the strict
     * grammar bans them only as binding identifiers) — they resolve
     * normally (the function's implicit arguments binding inside
     * function bodies; the spec's runtime ReferenceError when
     * unresolvable — typeof still yields "undefined", matching node's
     * typeof law; mikro has no global eval — the eval family is out
     * of profile). Every other reserved word is unreadable
     * everywhere. */
    if (strcmp(s, "eval") == 0 || strcmp(s, "arguments") == 0) return 0;
    return is_reserved(s);
}

int str_is(Token t, const char* s) {
    /* an escaped identifier (f\u006fr) is a binding, never a keyword —
     * the one choke point for every contextual keyword dispatch */
    return t.type == TOK_ID && !t.esc && t.id &&
           strcmp(t.id, s) == 0;
}

/* — expressions — */

static void parse_expression(Compiler* c);
void parse_assignment(Compiler* c);
static void clear_ref_state(Compiler* c); /* reference-boundary signals;
                    definition sits before parse_unary */
void parse_statement(Compiler* c);
static void parse_import_statement(Compiler* c);
static void parse_export_statement(Compiler* c);
static void parse_block(Compiler* c);
static void parse_try(Compiler* c);
static void parse_throw(Compiler* c);
static void emit_abrupt_unwind(Compiler* c, uint32_t targetSeq);
void patch_at(Compiler* c, uint32_t idx, uint32_t patch); /*      the yield op's b carries its return-completion thunk's pc */
static void emit_finally_call(Compiler* c, uint32_t finIdx);

/* the destructuring faces moved with the pattern tier —
 * compile-internal.h declares them */
void parse_class(Compiler* c, int isDecl, size_t classPos);
void skip_parens(Compiler* c); /* skip balanced after a consumed '(' */
void skip_braces(Compiler* c); /* skip balanced after a consumed '{' */
int async_name_claim_scan(Compiler* c); /*  the `async` cover-grammar lookahead */
void compile_default_expr(Compiler* c, size_t pos); /* re-lex + emit */
void default_expr_skip(Compiler* parent, size_t pos); /* stream advance */

/* shared arg-list parse: emits argument expressions, consumes '(' ... ')'.
 * Spec-shaped spreads: any number of `...expr` at any argument position —
 * the mask (hasSpread) records which stack slots hold the iterables; the
 * VM's masked expand_spread splices them in place at the call. The old
 * single-trailing-spread-only boundary is removed. A comma after a
 * spread is the spec's ES2017 trailing-comma shape. */
uint32_t parse_call_args(Compiler* c, uint32_t* spreadMask) {
    Token lp = adv(c); /* '(' */
    if (lp.type != TOK_LPAREN) cerror(lp.pos, "expected '('");
    uint32_t argc = 0;
    *spreadMask = 0;
    /* the arguments are full expressions — the delete/prefix-update
     * operand laws never reach into them (`delete f(a.b)` reads a.b
     * and deletes nothing; the postfix arms see the mode cleared) */
    int savedDeleteArgs = c->deleteMode;
    c->deleteMode = 0;
    if (tok(c, 0).type == TOK_RPAREN) {
        adv(c);
        c->deleteMode = savedDeleteArgs;
        return argc;
    }
    for (;;) {
        /* trailing comma (ES2017): `f(a, b)` — ')' at loop top can only
         * follow a comma (the empty-args case is caught above) */
        if (tok(c, 0).type == TOK_RPAREN) {
            adv(c);
            c->deleteMode = savedDeleteArgs;
            return argc;
        }
        if (tok(c, 0).type == TOK_ELLIPSIS) {
            adv(c);
            if (argc >= 31)
                cerror(tok(c, 0).pos,
                       "SyntaxError: too many arguments before a spread "
                       "(profile mask bound)");
            parse_assignment(c); /* the spread iterable */
            clear_ref_state(c); /* the argument is a value — the spill is dead */
            *spreadMask |= (1u << argc);
            argc++;
            Token sep = adv(c);
            if (sep.type == TOK_ERROR) exit(1);
            if (sep.type == TOK_COMMA) continue;
            if (sep.type == TOK_RPAREN) { c->deleteMode = savedDeleteArgs; return argc; }
            cerror(sep.pos, "expected ',' or ')'");
        }
        parse_assignment(c);
        argc++;
        clear_ref_state(c); /* the argument is a value — the spill is dead */
        Token sep = adv(c);
        if (sep.type == TOK_ERROR) exit(1);
        if (sep.type == TOK_COMMA) continue;
        if (sep.type == TOK_RPAREN) { c->deleteMode = savedDeleteArgs; return argc; }
        cerror(sep.pos, "expected ',' or ')'");
    }
}

/* plain-identifier read with the TDZ law: a lexical whose initializer
 * hasn't run yet (the M_UNINITIALIZED seed), or a parameter reference
 * from inside a parameter initializer at/before its binding step —
 * the spec's ReferenceError. Lexical reads pay one tag compare. */
/* two hidden slots parked at the very front of the frame's
 * tail — emitted where sp == localCount (after parameters bind, before
 * any body operand), so the slots sit above the argument slots and
 * below every body operand. parse_class populates them; class members
 * BIND_HOME against them. Plain locals — never name-visible (hidden
 * names), no TDZ, freed with the frame. Reserving at unit entry (not
 * at the class site) keeps the frame invariant intact when a class
 * expression is evaluated deep inside an operand stack — e.g. as a
 * call argument, where mid-expression declare_binding would re-label
 * already-pushed operand slots as locals. */
void reserve_home_locals(Compiler* f, size_t pos) {
    f->homeInstSlot = (int)f->localCount;
    emit(f, OP_CONST, pool_add(f, M_UNDEFINED), 0);
    declare_binding(f, pos, hidden_name(), 0, 0);
    f->homeClsSlot = (int)f->localCount;
    emit(f, OP_CONST, pool_add(f, M_UNDEFINED), 0);
    declare_binding(f, pos, hidden_name(), 0, 0);
}

static void emit_binding_read(Compiler* c, Binding* b, const char* name) {
    int paramUnbound = c->paramTdzFloor != 0xFFFFFFFFu &&
                       b->slot < c->unitNparams &&
                       b->slot >= c->paramTdzFloor;
    if (paramUnbound || !b->isVar) {
        emit(c, OP_TDZ_LOCAL, b->slot,
             pool_add(c, m_ptr_value(m_string_new(name,
                                                  (uint32_t)strlen(name)))));
        return;
    }
    emit(c, OP_GET_LOCAL, b->slot, 0);
}

/* local/upvalue/host resolution for a plain identifier read */
void emit_identifier_read(Compiler* c, const char* name, size_t pos) {
    /* class field initializers / static initialization blocks: the
     * spec's early error — `arguments` is banned outright (V8:
     * "'arguments' is not allowed in class field initializer or static
     * initialization block"); micro is loud at the same shape */
    if (c->inFieldInit && strcmp(name, "arguments") == 0)
        cerror(pos, "SyntaxError: 'arguments' is not allowed in class "
                    "field initializer or static initialization block");
    Binding* b = find_binding(c, name);
    if (b) {
        emit_binding_read(c, b, name);
        return;
    }
    int up = resolve_upvalue(c, name);
    if (up >= 0) {
        emit(c, OP_GET_UPVALUE, (uint32_t)up, 0);
        return;
    }
    int gi = host_global_index(name);
    if (gi >= 0) {
        emit(c, OP_GET_GLOBAL, (uint32_t)gi, 0);
        return;
    }
    /* undeclared: the spec's runtime ReferenceError at the execution
     * point, catchable — never a silent miss */
    emit(c, OP_GET_GLOBAL_DYNAMIC,
         pool_add(c, m_ptr_value(m_string_new(name,
                                (uint32_t)strlen(name)))), 0);
}


void scan_region(Lexer* lx, int depthBase, RegionScan* rs);
void enter_region(Compiler* c, RegionScan* rs);
static void region_drop_vars(RegionScan* rs);
uint32_t register_fndef(Compiler* c, const char* name);

/* — function expressions, arrows, methods — */


/*
 * Param list with defaults, compiled into the child unit as an entry
 * prelude: for each default, `slot === undefined ? slot = expr : 0`.
 * Defaults may reference earlier parameters — bindings exist by then.
 * Emission is stack-balanced at every path, per the frame invariant.
 */
/* nparams on FnDef is the fixed argument count; a rest parameter owns
 * the slot right after it (and is always the last), so when present the
 * fixed count equals its slot */
uint32_t fixed_nparams(uint32_t nparams, uint32_t restSlot) {
    return restSlot != 0xFFFFFFFFu ? restSlot : nparams;
}

uint32_t parse_params(Compiler* f) {
    Token lp = adv(f);
    if (lp.type != TOK_LPAREN) cerror(lp.pos, "expected '('");
    f->restSlot = 0xFFFFFFFFu;
    int sawPatternParam = 0;
    uint32_t n = 0;
    if (tok(f, 0).type == TOK_RPAREN) {
        adv(f);
        return 0;
    }
    for (;;) {
        Token p = tok(f, 0);
        /* trailing comma (ES2017): `(a, b)` — reaching ')' at the top
         * of the loop can only happen right after a comma */
        if (p.type == TOK_RPAREN) { adv(f); break; }
        int isRest = 0;
        if (p.type == TOK_ELLIPSIS) { adv(f); p = tok(f, 0); isRest = 1; }
        if (isRest && (p.type == TOK_LBRACE || p.type == TOK_LBRACKET)) {
            /* rest destructuring: the array itself is the hidden slot;
             * the leaves bind from it like any pattern parameter —
             * deferred (see the plain-pattern arm below for why).
             * The pattern is its own TDZ floor: references to parameters
             * at slot >= its own are not yet initialized */
            int isObj = p.type == TOK_LBRACE;
            size_t patPos = p.pos;
            adv(f); /* opening bracket */
            f->paramTdzFloor = n;
            struct PNode* pat = parse_pattern_build(f, isObj, 0);
            f->paramTdzFloor = 0xFFFFFFFFu;
            declare_binding(f, patPos, hidden_name(), 0, 0);
            n++;
            f->restSlot = n - 1;
            if (tok(f, 0).type == TOK_ASSIGN)
                cerror(tok(f, 0).pos, "SyntaxError: a rest parameter cannot have a default");
            if (f->deferredCount >= 8)
                cerror(patPos, "SyntaxError: too many pattern parameters "
                               "(profile bound)");
            f->deferredPats[f->deferredCount] = pat;
            f->deferredSlots[f->deferredCount] = n - 1;
            f->deferredCount++;
            sawPatternParam = 1;
        } else if (p.type == TOK_LBRACE || p.type == TOK_LBRACKET) {
            /* destructuring parameter — the shared pattern machinery does
             * the work; the raw argument becomes a hidden slot so the VM
             * files it in order and the leaves bind from it. The
             * prelude (GET_LOCAL slot + emit_pattern) is deferred until
             * after the arguments-slot record exists: emitting here made
             * the parked/leaf slot numbers collide with the arguments
             * slot the VM plants at nparams (the frame invariant only
             * holds once every pre-param record is on the books) */
            int isObj = p.type == TOK_LBRACE;
            size_t patPos = p.pos;
            adv(f); /* opening bracket */
            f->paramTdzFloor = n; /* the pattern's own TDZ floor */
            struct PNode* pat = parse_pattern_build(f, isObj, 0);
            declare_binding(f, patPos, hidden_name(), 0, 0);
            n++;
            /* the floor stays armed through the optional pattern's
             * default: references to params at slot >= its own are not
             * yet initialized (spec: the pattern's binding completes
             * only when its initializer does) */
            if (tok(f, 0).type == TOK_ASSIGN) {
                if (f->firstDefault == 0xFFFFFFFFu)
                    f->firstDefault = (uint32_t)(n - 1);
                /* optional pattern parameter: undefined arg → default */
                adv(f);
                emit(f, OP_GET_LOCAL, n - 1, 0);
                emit(f, OP_IS_UNDEF, 0, 0);
                uint32_t keep = emit(f, OP_JMP_IF_FALSE, 0, 0);
                parse_assignment(f);
                emit(f, OP_SET_LOCAL, n - 1, 0);
                emit(f, OP_POP, 0, 0);
                patch_jump(f, keep);
            }
            f->paramTdzFloor = 0xFFFFFFFFu;
            if (f->deferredCount >= 8)
                cerror(patPos, "SyntaxError: too many pattern parameters "
                               "(profile bound)");
            f->deferredPats[f->deferredCount] = pat;
            f->deferredSlots[f->deferredCount] = n - 1;
            f->deferredCount++;
            sawPatternParam = 1;
        } else {
            Token idTok = adv(f);
            if (idTok.type == TOK_ERROR) exit(1);
            if (idTok.type != TOK_ID)
                cerror(idTok.pos, "expected parameter name");
            if (isRest && is_reserved(idTok.id))
                cerror(idTok.pos, "SyntaxError: '%s' is reserved", idTok.id);
            if (is_reserved(idTok.id))
                cerror(idTok.pos, "SyntaxError: '%s' is reserved", idTok.id);
            if (strcmp(idTok.id, "arguments") == 0)
                cerror(idTok.pos,
                       "SyntaxError: 'arguments' may not be a parameter "
                       "name in strict mode");
            if (find_binding_in_scope(f, idTok.id))
                cerror(idTok.pos, "SyntaxError: duplicate parameter '%s'", idTok.id);
            declare_binding(f, idTok.pos, idTok.id, 0, 1);
            n++;
            if (isRest) f->restSlot = n - 1;

            if (tok(f, 0).type == TOK_ASSIGN) {
                if (isRest)
                    cerror(tok(f, 0).pos, "SyntaxError: a rest parameter cannot have a default");
                if (sawPatternParam)
                    cerror(tok(f, 0).pos,
                           "SyntaxError: a defaulted parameter may not follow "
                           "a pattern parameter (profile shape — pattern-prelude "
                           "deferral preserves call-time order)");
                if (f->firstDefault == 0xFFFFFFFFu)
                    f->firstDefault = (uint32_t)(n - 1);
                if (f->deferredDefCount >= 8)
                    cerror(tok(f, 0).pos, "SyntaxError: too many defaulted "
                                          "parameters (profile bound)");
                adv(f); /* '=' */
                /* deferred: emit the undefined-check prelude at flush
                 * time (after the arguments binding, so defaults may
                 * reference it), re-lexed from this position — the
                 * same technique as pattern-leaf defaults */
                f->deferredDefPos[f->deferredDefCount] = tok(f, 0).pos;
                f->deferredDefSlot[f->deferredDefCount] = n - 1;
                f->deferredDefCount++;
                skip_default_tokens_param(f);
            }
        }

        Token sep = adv(f);
        if (sep.type == TOK_ERROR) exit(1);
        if (isRest) {
            /* V8 truth: `(...rest)` is a SyntaxError ("Rest parameter
             * must be last") — a comma is never legal after a rest */
            if (sep.type != TOK_RPAREN)
                cerror(sep.pos, "SyntaxError: a rest parameter must be the last parameter");
            break;
        }
        if (sep.type == TOK_COMMA) continue;
        if (sep.type == TOK_RPAREN) break;
        cerror(sep.pos, "expected ',' or ')' in parameters");
    }
    return n;
}

/* Emit every parameter's binding step in textual order: pattern preludes
 * (GET_LOCAL slot + emit_pattern) and defaulted plain params (the
 * undefined-check block), one OP_PARAM_BIND each to advance the frame's
 * paramBound — the TDZ bookkeeping for references to later parameters.
 * Called after all param-slot records exist (and after the arguments-slot
 * binding, where the arm reserves one) so the parked/leaf slot numbers
 * land above the frame's reserved space — emitting inside parse_params
 * made them collide with the arguments slot the VM plants at nparams.
 * Default expressions compile with the TDZ floor armed at the parameter's
 * slot, so a reference to itself or a later param is a TDZ read. */
void flush_param_preludes(Compiler* f) {
    for (uint32_t k = 0; k < f->unitNparams; k++) {
        for (uint32_t i = 0; i < f->deferredCount; i++) {
            if (f->deferredSlots[i] != k) continue;
            f->paramTdzFloor = k; /* the pattern's leaves carry their own */
            emit(f, OP_GET_LOCAL, k, 0);
            emit_pattern(f, f->deferredPats[i], 0, 0);
            pnode_free(f->deferredPats[i]);
            f->paramTdzFloor = 0xFFFFFFFFu;
            break;
        }
        for (uint32_t i = 0; i < f->deferredDefCount; i++) {
            if (f->deferredDefSlot[i] != k) continue;
            f->paramTdzFloor = k;
            emit(f, OP_GET_LOCAL, k, 0);
            emit(f, OP_IS_UNDEF, 0, 0);
            uint32_t keep = emit(f, OP_JMP_IF_FALSE, 0, 0);
            compile_default_expr(f, f->deferredDefPos[i]);
            emit(f, OP_SET_LOCAL, k, 0);
            if (is_anonymous_fn_def_at(f, f->deferredDefPos[i])) {
                const char* pname = f->locals[k].name;
                emit(f, OP_INFER_FN_NAME, k,
                     pool_add(f, m_ptr_value(m_string_new(
                         pname, (uint32_t)strlen(pname)))));
            }
            emit(f, OP_POP, 0, 0);
            patch_jump(f, keep);
            f->paramTdzFloor = 0xFFFFFFFFu;
            break;
        }
        emit(f, OP_PARAM_BIND, k, 0);
    }
    f->deferredCount = 0;
    f->deferredDefCount = 0;
}

/* — child-lexer mode state —
 * Child compilers (function expressions, class constructors, finally
 * wrappers) lex their unit on a fresh Lexer and, at the end, the parent
 * adopts it wholesale (`parent->lx = f.lx` — position and lookahead).
 * The fresh lexer starts with zero paren/template mode state, which
 * would silently wipe the parent's: the '}' closing a template
 * interpolation would lex as an ordinary rbrace and template scans
 * desync (e.g. `console.log(`x {a => b} y`)`). Scope state is
 * positional context of the parent's constructs, so save it when the
 * child is created and restore it when the parent adopts. */
void m_lex_mode_save(MLexMode* m, const Lexer* lx) {
    m->tstack = lx->tstack;
    memcpy(m->tbrace, lx->tbrace, sizeof m->tbrace);
    m->parenDepth = lx->parenDepth;
    memcpy(m->pcontrol, lx->pcontrol, sizeof m->pcontrol);
    m->pendingKw = lx->pendingKw;
}
void m_lex_mode_restore(Lexer* lx, const MLexMode* m) {
    lx->tstack = m->tstack;
    memcpy(lx->tbrace, m->tbrace, sizeof m->tbrace);
    lx->parenDepth = m->parenDepth;
    memcpy(lx->pcontrol, m->pcontrol, sizeof m->pcontrol);
    lx->pendingKw = m->pendingKw;
}

/*
 * Compiles an expression-position function into its own unit, as a child
 * of `parent` (upvalue resolution walks parent's bindings, exactly like
 * hoisted declarations). Lexes from `pos` on a private lexer; on return,
 * the parent's lexer adopts the child's position and its lookahead queue
 * resets — tokens are re-lexed deterministically. index discipline: the
 * functions array reallocs during nested compiles, so no FnDef pointers.
 */
/* genKind: 0 plain, 1 sync generator (the call mints the face),
 * 2 async generator (isAsync and isGenerator both set —
 * the body's awaits ride the suspension, its yields settle the
 * request queue's head promise; the face is the async proto's).
 * spanPos is the position of the function's first visual token
 * (async/get/set-star — never `static`, which drops from the toString
 * span); the child stream starts at the intro token (`function`,
 * '(' or a param), which is the same offset for FK_EXPR/FK_ARROW */
uint32_t compile_expr_function(Compiler* parent, size_t pos, int kind,
                                       const char* debugName, int isAsync,
                                       int genKind, size_t spanPos) {
    uint32_t fnIdx = register_fndef(parent, debugName ? debugName : "");
    parent->prog->functions[fnIdx].spanStart = (uint32_t)spanPos;
    parent->prog->functions[fnIdx].isArrow = (kind == FK_ARROW || kind == FK_ARROW1);
    parent->prog->functions[fnIdx].isAsync = (uint8_t)isAsync;
    parent->prog->functions[fnIdx].isMethod =
        (uint8_t)(kind == FK_METHOD);
    parent->prog->functions[fnIdx].isGenerator =
        genKind != 0 ? 1 : 0;
    /* the [[HomeObject]] mint kind (1 = literal member, 2 =
     * instance member / constructor, 3 = static member); 0 = none */
    {
        uint8_t hk = 0;
        if (kind == FK_METHOD || kind == FK_STATIC_BLOCK || kind == FK_INIT) {
            hk = (uint8_t)parent->homeCtx;
            if (kind == FK_INIT && debugName &&
                (strcmp(debugName, "computed key") == 0 ||
                 strcmp(debugName, "__proto__ value") == 0))
                hk = 4; /* evaluated in the enclosing scope, exactly
                         * where the thunk mints — inherit the enclosing
                         * fn's [[HomeObject]] like an arrow (opcode
                         * bind-at-mint law); never a member itself */
        }
        parent->prog->functions[fnIdx].homeKind = hk;
    }

    MLexMode parentMode;
    m_lex_mode_save(&parentMode, &parent->lx);

    Compiler f = {0}; f.restSlot = 0xFFFFFFFFu; f.selfSlot = 0xFFFFFFFFu; f.paramTdzFloor = 0xFFFFFFFFu;
    f.firstDefault = 0xFFFFFFFFu;
    f.privTable = parent->privTable;   /* class-private names see the body */
    f.prog = parent->prog;
    f.enclosing = parent;
    f.isFunction = 1;
    f.isAsync = isAsync;
    f.isMethod = (kind == FK_METHOD);
    f.isGenerator = genKind != 0;
    /* the home bookkeeping. Arrows have no home of their own
     * (the closure inherits the enclosing unit's at OP_CLOSURE), and a
     * computed-key thunk is never a member — neither mints a home.
     * Methods, accessors, static blocks, field initializers take the
     * enclosing class/literal's context (2 or 3 / 1) minted as the
     * FnDef's homeKind; plain functions rest at none. */
    f.homeInstSlot = -1;
    f.homeClsSlot = -1;
    f.homeCtx = 0;
    f.superBase = 0;
    f.superHome = (kind == FK_ARROW || kind == FK_ARROW1) ? parent->superHome
                : (kind == FK_METHOD || kind == FK_STATIC_BLOCK) ? 1
                : kind == FK_INIT && debugName &&
                  (strcmp(debugName, "computed key") == 0 ||
                   strcmp(debugName, "__proto__ value") == 0)
                    ? parent->superHome /* enclosing-scope evaluation */
                : kind == FK_INIT ? 1 : 0;
    /* a computed-key expression rides the nearest enclosing generator's
     * yield-identifiability (the finally-wrapper law): isGenerator on the
     * compiler-local only — the FnDef flag stays 0, no OP_GEN_PSTART is
     * emitted (the FK_INIT arm never emits one), and the runtime's
     * JS→JS frame inheritance (genNode/genFloor) makes OP_YIELD inside
     * the thunk capture through it exactly like a yield above the
     * generator floor */
    if (kind == FK_INIT && debugName && strcmp(debugName, "computed key") == 0)
        f.isGenerator = parent->isGenerator;
    f.isAsyncGen = genKind == 2;
    /* field initializers / static blocks: the spec's `arguments` ban is
     * enforced at every identifier read inside them; arrows inherit
     * the ban (no arguments binding of their own), methods and
     * function expressions start clean (own arguments) */
    f.inFieldInit = (kind == FK_INIT || kind == FK_STATIC_BLOCK) ||
                    (parent->inFieldInit &&
                     (kind == FK_ARROW || kind == FK_ARROW1));
    /* the lexical super() reach: only arrows inherit the enclosing derived
     * ctor's function environment (spec: MakeMethod never applies to
     * arrows); every other kind starts with fresh arguments/super state */
    f.lexInDerivedCtor = (kind == FK_ARROW || kind == FK_ARROW1) &&
                         ((parent->isCtor && parent->isDerived) ||
                          parent->lexInDerivedCtor);
    f.defIdx = fnIdx;
    f.unit = calloc(1, sizeof(Program));
    if (!f.unit) m_fatal("out of memory");
    lex_init(&f.lx, parent->lx.src, parent->lx.len);
    f.lx.pos = pos;

    uint32_t nparams = 0;

    /* NOTE: the caller consumes the leading 'async' (and an async-
     * generator '*' marker) itself; this child's stream starts at the
     * function-intro token ('function' / '(' / param id), exactly like a
     * non-async compile. isAsync is purely a unit annotation. */

    if (kind == FK_EXPR) {
        Token kw = adv(&f);
        if (kw.type != TOK_ID || strcmp(kw.id, "function") != 0)
            cerror(kw.pos, "internal: function-expr desync");
        free(kw.id);
        Token nm = tok(&f, 0);
        if (nm.type == TOK_STAR) {
            /* `function* () {}` / `async function* () {}` — the
             * anonymous generator expressions. The call site peeks
             * the star and sends genKind 1 (sync) or 2 (async), so
             * the top-of-function flags are already minted; only the
             * star token is consumed here (isGenerator keys off
             * the flag minted at the call site, not the marker) */
            adv(&f);
            nm = tok(&f, 0);
        }
        char* nfeName = NULL; /* owned; the explicit name */
        if (nm.type == TOK_ID) {
            Token n = adv(&f);
            if (is_reserved(n.id))
                cerror(n.pos, "SyntaxError: '%s' is reserved", n.id);
            nfeName = n.id; /* owned: the name token */
        }
        nparams = parse_params(&f); f.unitNparams = nparams;
        declare_binding(&f, f.lx.pos, xstrdup("arguments"), 0, 1);
    f.prog->functions[f.defIdx].hasArgsSlot = 1;
    if (nfeName) {
        /* the named
         * function expression — esbuild's __commonJS prelude carries
         * `(cb, mod) => function __require() {...}`, so the deployed
         * single-file bundles demand the form. The name is a const
         * binding visible only inside the body (and the default-param
         * prelude — spec scope), initialized to the closure itself
         * at entry; the def name is the explicit one (beats the
         * assignment-inference law, exactly node's precedence) */
        free(parent->prog->functions[fnIdx].name); /* the "" placeholder */
        parent->prog->functions[fnIdx].name = xstrdup(nfeName);
        /* the region-binding convention: a declared slot's placeholder
         * rides the stack (enter_region does the same for lets), then
         * the entry op fills it with the closure itself */
        emit(&f, OP_CONST, pool_add(&f, M_UNDEFINED), 0);
        declare_binding(&f, f.lx.pos, nfeName, 1, 0);
        nfeName = NULL; /* ownership passed to the binding */
        f.selfSlot = f.locals[f.localCount - 1].slot;
        emit(&f, OP_SELF_LOCAL, f.locals[f.localCount - 1].slot, 0);
    }
    flush_param_preludes(&f);
    if (f.isGenerator) emit(&f, OP_GEN_PSTART, 0, 0);
    } else if (kind == FK_METHOD) {
        nparams = parse_params(&f); f.unitNparams = nparams;
        declare_binding(&f, f.lx.pos, xstrdup("arguments"), 0, 1);
    f.prog->functions[f.defIdx].hasArgsSlot = 1;
    flush_param_preludes(&f);
    if (f.isGenerator) emit(&f, OP_GEN_PSTART, 0, 0);
    } else if (kind == FK_STATIC_BLOCK) {
        nparams = 0; /* the child starts at '{'; blockBody branch takes it */
    } else if (kind == FK_INIT) {
        nparams = 0; /* the child starts at the expression; returns it */
    } else if (kind == FK_ARROW) {
        Token lp = tok(&f, 0);
        if (lp.type != TOK_LPAREN) cerror(lp.pos, "expected '(' in arrow parameters");
        nparams = parse_params(&f); f.unitNparams = nparams;
        flush_param_preludes(&f); /* arrows reserve no arguments slot */
        Token ar = adv(&f);
        if (ar.type != TOK_ARROW) cerror(ar.pos, "expected '=>'");
    } else { /* FK_ARROW1 */
        Token p = adv(&f);
        if (p.type != TOK_ID) cerror(p.pos, "expected arrow parameter");
        if (is_reserved(p.id))
            cerror(p.pos, "SyntaxError: '%s' is reserved", p.id);
        if (strcmp(p.id, "arguments") == 0)
            cerror(p.pos,
                   "SyntaxError: 'arguments' may not be a parameter "
                   "name in strict mode");
        declare_binding(&f, p.pos, p.id, 0, 1);
        nparams = 1; f.unitNparams = 1;
        emit(&f, OP_PARAM_BIND, 0, 0);
        Token ar = adv(&f);
        if (ar.type != TOK_ARROW) cerror(ar.pos, "expected '=>'");
    }

    reserve_home_locals(&f, tok(&f, 0).pos); /*  homes */

    int blockBody = 1;
    if (kind == FK_ARROW || kind == FK_ARROW1)
        blockBody = (tok(&f, 0).type == TOK_LBRACE);
    if (kind == FK_INIT) blockBody = 0;

    if (blockBody) {
        Token lb = adv(&f);
        if (lb.type != TOK_LBRACE) cerror(lb.pos, "expected '{' to open function body");

        RegionScan rs = {0};
        Lexer scanLx = f.lx;
        scan_region(&scanLx, 1, &rs);
        if (rs.err) exit(1); /* lexer error already reported */
        enter_region(&f, &rs);
        free(rs.fns);
        free(rs.lets);

        while (tok(&f, 0).type != TOK_RBRACE && tok(&f, 0).type != TOK_EOF)
            parse_statement(&f);
        Token rb = adv(&f);
        if (rb.type != TOK_RBRACE) cerror(rb.pos, "expected '}' to close function body");

        emit(&f, OP_CONST, pool_add(&f, M_UNDEFINED), 0); /* implicit return */
        emit(&f, OP_RETURN, 0, 0);
    } else {
        parse_assignment(&f); /* expression body: implicit return of value */
        emit(&f, OP_RETURN, 0, 0);
    }

    parent->prog->functions[fnIdx].code = f.unit;
    parent->prog->functions[fnIdx].restSlot = f.restSlot;
    parent->prog->functions[fnIdx].firstDefault = f.firstDefault;
    parent->prog->functions[fnIdx].nparams = fixed_nparams(nparams, f.restSlot);
    /* the toString span runs [spanPos, just past the last
     * token the body consumed] — the exact fn-body end (node prints
     * `() => 3`, not `() => 3 ;`) */
    parent->prog->functions[fnIdx].spanEnd = (uint32_t)f.lastConsumed;

    /* The child lexed ahead of its own consumption (lookahead queues);
     * its stream position and queue are the authority. Transfer both —
     * tokens the child peeked but didn't consume (e.g. the ')' wrapping a
     * parenthesized arrow) belong to the parent's continuation. The mode
     * state, however, belongs to the parent's constructs (open template
     * interpolations, in-flight control parens). */
    parent->lx = f.lx;
    m_lex_mode_restore(&parent->lx, &parentMode);
    for (int i = 0; i < f.tcount; i++) {
        parent->buf[i] = f.buf[i];
        parent->lastEnd[i] = f.lastEnd[i]; /*  spans travel home */
    }
    parent->tcount = f.tcount;
    parent->lastConsumed = f.lastConsumed;
    return fnIdx;
}

/*
 * Is the '(' at `from` the start of an arrow's parameter list? Peeks with a
 * throwaway lexer: balanced parens, then '=>'. Invalid parameter shapes
 * real parse errors are reported when the shape really is an arrow.
 */
static int arrow_probe(Compiler* c, size_t from) {
    Lexer lx = c->lx;
    lx.pos = from;

    Token lp = lex_next(&lx);
    if (lp.id) free(lp.id);
    if (lp.type != TOK_LPAREN) return 0;

    int depth = 1;
    for (;;) {
        Token k = lex_next(&lx);
        if (k.type == TOK_EOF || k.type == TOK_ERROR) return 0;
        if (k.id) free(k.id);
        if (k.type == TOK_LPAREN) depth++;
        else if (k.type == TOK_RPAREN) {
            depth--;
            if (depth == 0) break;
        }
    }

    Token ar = lex_next(&lx);
    if (ar.id) free(ar.id);
    return ar.type == TOK_ARROW;
}

/* Assignment-pattern probe (cover grammar): does the balanced {...} or
 * [...] starting at `from` close immediately before an `=`? In
 * expression position that shape means only a destructuring assignment
 * — a literal followed by `=` is never valid — so the probe is
 * ambiguity-free. Statement-level braces never close onto `=` either
 * (blocks are never assignment targets), making the same test exact
 * for the block-vs-pattern-statement cover resolution. */
static int pattern_assign_probe(Compiler* c, size_t from, TokenType open) {
    Lexer lx = c->lx;
    lx.pos = from;
    TokenType close = (open == TOK_LBRACE) ? TOK_RBRACE : TOK_RBRACKET;
    int depth = 0;
    for (;;) {
        Token k = lex_next(&lx);
        if (k.type == TOK_EOF || k.type == TOK_ERROR) return 0;
        if (k.id) free(k.id);
        if (k.type == open) depth++;
        else if (k.type == close) {
            depth--;
            if (depth == 0) break;
        }
    }
    Token nx = lex_next(&lx);
    if (nx.id) free(nx.id);
    return nx.type == TOK_ASSIGN;
}
/* balanced-literal probe for the member-target refusal: returns 1 when
 * a `.`/`[`/`?.` follows the literal's closer — the whole literal was a
 * member expression as an assignment target (loud refusal) */
int member_after_literal(Compiler* c, size_t from, TokenType open) {
    Lexer lx = c->lx;
    lx.pos = from;
    TokenType close = (open == TOK_LBRACE) ? TOK_RBRACE : TOK_RBRACKET;
    int depth = 0;
    for (;;) {
        Token k = lex_next(&lx);
        if (k.type == TOK_EOF || k.type == TOK_ERROR) return 0;
        if (k.id) free(k.id);
        if (k.type == open) depth++;
        else if (k.type == close) {
            depth--;
            if (depth == 0) break;
        }
    }
    Token nx = lex_next(&lx);
    int result = (nx.type == TOK_DOT || nx.type == TOK_LBRACKET ||
                  nx.type == TOK_OPTCHAIN) ? 1 : 0;
    if (nx.id) free(nx.id);
    return result;
}
/* balanced-pattern probe for the for-head: returns 1 when `of` follows
 * the closer, 2 when `in` does, 0 otherwise (the statement-cover law) */
static int forof_after_pattern(Compiler* c, size_t from, TokenType open) {
    Lexer lx = c->lx;
    lx.pos = from;
    TokenType close = (open == TOK_LBRACE) ? TOK_RBRACE : TOK_RBRACKET;
    int depth = 0;
    for (;;) {
        Token k = lex_next(&lx);
        if (k.type == TOK_EOF || k.type == TOK_ERROR) return 0;
        if (k.id) free(k.id);
        if (k.type == open) depth++;
        else if (k.type == close) {
            depth--;
            if (depth == 0) break;
        }
    }
    Token nx = lex_next(&lx);
    int result = 0;
    if (nx.type == TOK_ID && !nx.esc && nx.id) {
        if (strcmp(nx.id, "of") == 0) result = 1;
        else if (strcmp(nx.id, "in") == 0) result = 2;
    }
    if (nx.id) free(nx.id);
    return result;
}
static void parse_object_literal(Compiler* c, Token lb) {
    int savedHomeCtx = c->homeCtx;
    c->homeCtx = 1; /* literal members: home = the literal */
    uint32_t n = 0;
    int building = 0; /* 1 after a spread froze the pairs into an object */
    /* accessors install inline at their parse position (source order):
     * the first accessor freezes earlier static pairs into the object
     * (like a spread) and flips the literal into builder mode; pairs
     * after it OP_OBJ_PUSH in order — spec "last definition wins"
     * holds between data and accessor definitions of the same name. */
    /* literal `__proto__: v` sets the chain (not a data key). The value
     * compiles as a deferred FK_INIT — evaluation-order deviation for
     * this shape only, documented. */
    uint32_t protoFn = 0; /* 0 = none; shifted +1 */
    size_t protoPos = 0;
    if (tok(c, 0).type != TOK_RBRACE) {
        for (;;) {
            if (tok(c, 0).type == TOK_ELLIPSIS) {
                adv(c);
                if (!building) {
                    emit(c, OP_NEWOBJ, n, 0); /* freeze accumulated pairs */
                    n = 0;
                    building = 1;
                }
                { int savedDel = c->deleteMode; c->deleteMode = 0; /* spread is a value position */
                  parse_assignment(c);
                  c->deleteMode = savedDel; }
                emit(c, OP_OBJ_SPREAD, 0, 0);
                Token sep = adv(c);
                if (sep.type == TOK_ERROR) exit(1);
                if (sep.type == TOK_COMMA) {
                    if (tok(c, 0).type == TOK_RBRACE) { adv(c); break; } /* trailing comma: consume the '}' */
                    continue;
                }
                if (sep.type == TOK_RBRACE) break;
                cerror(sep.pos, "expected ',' or '}' in object literal");
                continue;
            }

            /* bare-star object-literal methods: `{ *gen() {} }` — a real
             * generator method (the FnDef carries isGenerator).
             * The async `*gen` flavor keeps its branch below and refuses
             * loudly — the async-iteration tier. */
            if (tok(c, 0).type == TOK_STAR) {
                size_t oStarPos = tok(c, 0).pos;
                adv(c); /* '*' */
                Token gk = adv(c);
                if (gk.type == TOK_ERROR) exit(1);
                if (gk.type == TOK_LBRACKET) {
                    /* *[expr]() {} — the computed-name generator method:
                     * the same key/value emission the computed-method arm
                     * runs (the thunk INVOKEs, then OP_OBJ_PUSH_DYN) */
                    if (!building) {
                        emit(c, OP_NEWOBJ, n, 0);
                        n = 0;
                        building = 1;
                    }
                    emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
                    uint32_t kf = compile_expr_function(c, tok(c, 0).pos,
                                                        FK_INIT,
                                                        "computed key", 0, 0,
                                                        tok(c, 0).pos);
                    emit(c, OP_CLOSURE, kf, c->prog->functions[kf].nUp);
                    emit(c, OP_INVOKE, 0, 0);
                    Token cb = adv(c);
                    if (cb.type != TOK_RBRACKET)
                        cerror(cb.pos, "expected ']' after computed property key");
                    if (tok(c, 0).type != TOK_LPAREN)
                        cerror(tok(c, 0).pos, "expected '(' in generator method");
                    uint32_t fnIdx =
                        compile_expr_function(c, tok(c, 0).pos, FK_METHOD,
                                              "", 0, 1, oStarPos);
                    emit(c, OP_CLOSURE, fnIdx, c->prog->functions[fnIdx].nUp);
                    emit(c, OP_OBJ_PUSH_DYN, 0, 0);
                    Token sepX = adv(c);
                    if (sepX.type == TOK_ERROR) exit(1);
                    if (sepX.type == TOK_COMMA) {
                        if (tok(c, 0).type == TOK_RBRACE) { adv(c); break; }
                        continue;
                    }
                    if (sepX.type == TOK_RBRACE) break;
                    cerror(sepX.pos, "expected ',' or '}' after generator method");
                    break;
                }
                if (gk.type != TOK_ID && gk.type != TOK_STRING &&
                    gk.type != TOK_NUMBER) {
                    if (gk.id) free(gk.id);
                    cerror(gk.pos, "SyntaxError: expected method name after '*'");
                }
                MString* gkstr =
                    gk.type == TOK_ID
                        ? m_string_new(gk.id, (uint32_t)strlen(gk.id))
                        : (gk.type == TOK_STRING
                               ? gk.str
                               : m_number_string(m_as_double(gk.num)));
                uint32_t gkPool = pool_add(c, m_ptr_value(gkstr));
                if (!building) emit(c, OP_CONST, gkPool, 0); /* key half */
                if (tok(c, 0).type != TOK_LPAREN) {
                    if (gk.type == TOK_ID) free(gk.id);
                    cerror(tok(c, 0).pos, "expected '(' in generator method");
                }
                char* gname = NULL;
                if (gk.type == TOK_ID) gname = xstrdup(gk.id);
                else if (gk.type == TOK_STRING)
                    gname = m_str_utf8dup(gkstr);
                else if (gk.type == TOK_NUMBER)
                    gname = m_str_utf8dup(m_number_string(m_as_double(gk.num)));
                uint32_t fnIdx =
                    compile_expr_function(c, tok(c, 0).pos, FK_METHOD,
                                          gname ? gname : "", 0, 1, oStarPos);
                free(gname);
                emit(c, OP_CLOSURE, fnIdx, c->prog->functions[fnIdx].nUp);
                if (building) emit(c, OP_OBJ_PUSH, gkPool, 0);
                else n++;
                if (gk.type == TOK_ID) free(gk.id);
                Token sepG = adv(c);
                if (sepG.type == TOK_ERROR) exit(1);
                if (sepG.type == TOK_COMMA) {
                    if (tok(c, 0).type == TOK_RBRACE) { adv(c); break; }
                    continue;
                }
                if (sepG.type == TOK_RBRACE) break;
                cerror(sepG.pos, "expected ',' or '}' after generator method");
                break;
            }

            /* key, with optional leading 'async' for async methods;
             * async *gen(){} parses as the documented-out genKind 2 (the
             * loud yield throw keeps real bundles loading) */
            int isAsyncObj = 0;
            int oGenKind = 0;
            size_t oSpanPos = 0;
            if (str_is(tok(c, 0), "async") && !tok(c, 1).nlb &&
                async_name_claim_scan(c)) {
                oSpanPos = tok(c, 0).pos; /* 'async' keeps in the span */
                int star = tok(c, 1).type == TOK_STAR;
                adv(c); /* 'async' */
                if (star) {
                    adv(c); /* '*' */
                    oGenKind = 2;
                }
                isAsyncObj = 1;
            }
            /* accessors: `get key() {}` / `set key(v) {}` — the key may
             * be an id, string/number literal, or [computed]. A data pair
             * named get/set (next ':'/'('/shorthand) keeps its old path. */
            if (tok(c, 0).type == TOK_ID &&
                (str_is(tok(c, 0), "get") || str_is(tok(c, 0), "set")) &&
                (tok(c, 1).type == TOK_ID || tok(c, 1).type == TOK_STRING ||
                 tok(c, 1).type == TOK_NUMBER || tok(c, 1).type == TOK_LBRACKET)) {
                Token gsk = adv(c); /* 'get' | 'set' */
                oSpanPos = gsk.pos;
                int isSetter = str_is(gsk, "set");
                if (gsk.id) free(gsk.id);
                /* earlier static pairs freeze into the object now (like a
                 * spread); from here every definition lands at its source
                 * position, so redefinitions order true */
                if (!building) {
                    emit(c, OP_NEWOBJ, n, 0);
                    n = 0;
                    building = 1;
                }
                if (tok(c, 0).type == TOK_LBRACKET) {
                    adv(c); /* '[' */
                    /* the computed-key thunk INVOKEs for its value: an
                     * explicit undefined receiver slot below the callee
                     * (the invoke retires the stack to the object) */
                    emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
                    uint32_t kf = compile_expr_function(c, tok(c, 0).pos,
                                                        FK_INIT, "computed key", 0,0,
                                                        tok(c, 0).pos);
                    emit(c, OP_CLOSURE, kf, c->prog->functions[kf].nUp);
                    emit(c, OP_INVOKE, 0, 0);
                    emit(c, OP_TO_PROPKEY, 0, 0);
                    Token rb = adv(c);
                    if (rb.type != TOK_RBRACKET)
                        cerror(rb.pos, "expected ']' after computed accessor name");
                } else {
                    Token kn = adv(c);
                    MString* ks = kn.type == TOK_ID
                        ? m_string_new(kn.id, (uint32_t)strlen(kn.id))
                        : (kn.type == TOK_STRING ? kn.str
                                                 : m_number_string(m_as_double(kn.num)));
                    if (kn.type == TOK_ID) free(kn.id);
                    emit(c, OP_CONST, pool_add(c, m_ptr_value(ks)), 0);
                }
                if (tok(c, 0).type != TOK_LPAREN)
                    cerror(tok(c, 0).pos, "expected '(' in accessor definition");
                uint32_t fnIdx = compile_expr_function(c, tok(c, 0).pos,
                                                       FK_METHOD,
                                                       isSetter ? "set" : "get", 0,0,
                                                       oSpanPos);
                /* the absent side carries undefined; the VM arm merges
                 * get-x/set-x definitions into one accessor pair */
                if (isSetter) emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
                emit(c, OP_CLOSURE, fnIdx, c->prog->functions[fnIdx].nUp);
                if (!isSetter) emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
                emit(c, OP_OBJ_ACCESSOR, 0, 0);
                Token sepA = adv(c);
                if (sepA.type == TOK_COMMA) { if (tok(c, 0).type == TOK_RBRACE) { adv(c); break; } continue; }
                if (sepA.type != TOK_RBRACE)
                    cerror(sepA.pos, "expected ',' or '}' after accessor");
                break;
            }
            Token key = adv(c);
            if (!oSpanPos) oSpanPos = key.pos;
            if (getenv("MIKRO_DEBUG")) {
                Token peek = tok(c, 0);
                fprintf(stderr, "[objkey] key.type=%d id=%s | next.type=%d id=%s\n",
                        key.type, key.id ? key.id : "-",
                        peek.type, peek.type == TOK_ID && peek.id ? peek.id : "-");
            }
            if (key.type == TOK_ERROR) exit(1);
            if (key.type == TOK_LBRACKET) {
                /* computed key: [expr] — evaluated at literal build time.
                 * Freezes any accumulated pairs into an object first (like
                 * a spread); the key reduces to string/symbol at run
                 * time (method shorthand rides the same arm). */
                if (!building) {
                    emit(c, OP_NEWOBJ, n, 0);
                    n = 0;
                    building = 1;
                }
                parse_assignment(c); /* the key expression */
                emit(c, OP_TO_PROPKEY, 0, 0); /* spec: ToPropertyKey at
                    the key position, before the value — the pair mint
                    would run it after the value evaluated otherwise */
                Token cb = adv(c);
                if (cb.type != TOK_RBRACKET)
                    cerror(cb.pos, "SyntaxError: expected ']' after computed property key");
                if (tok(c, 0).type == TOK_LPAREN) {
                    /* computed method shorthand : [expr]() { body }
                     * — the key reduces as OP_OBJ_PUSH_DYN does (a symbol
                     * key stays a symbol, anything else ToString) and the
                     * function is the value */
                    uint32_t fnIdx =
                        compile_expr_function(c, tok(c, 0).pos,
                                              FK_METHOD, "", isAsyncObj,
                                              oGenKind, oSpanPos);
                    emit(c, OP_CLOSURE, fnIdx, c->prog->functions[fnIdx].nUp);
                } else if (tok(c, 0).type != TOK_COLON) {
                    cerror(tok(c, 0).pos,
                           "SyntaxError: computed keys in the Mikro profile need ': value'");
                } else {
                    adv(c); /* ':' */
                    { int savedDel = c->deleteMode; c->deleteMode = 0; /* literal values are not delete targets */
                      parse_assignment(c);
                      c->deleteMode = savedDel; }
                }
                emit(c, OP_OBJ_PUSH_DYN, 0, 0);
                Token sep = adv(c);
                if (sep.type == TOK_ERROR) exit(1);
                if (sep.type == TOK_COMMA) {
                    if (tok(c, 0).type == TOK_RBRACE) { adv(c); break; } /* consume the '}' */
                    continue;
                }
                if (sep.type == TOK_RBRACE) break;
                cerror(sep.pos, "expected ',' or '}' in object literal");
            }
            MString* kstr;
            if (key.type == TOK_ID) {
                kstr = m_string_new(key.id, (uint32_t)strlen(key.id));
            } else if (key.type == TOK_STRING) {
                kstr = key.str;
            } else if (key.type == TOK_NUMBER) {
                kstr = m_number_string(m_as_double(key.num));
            } else {
                cerror(key.pos, "expected property key");
            }
            /* literal __proto__: sets the chain (not a data key) —
             * identifier or plain string key `{"__proto__": v}` (V8
             * truth: only the computed form is a data property). The
             * value compiles as a deferred FK_INIT, installed after the
             * object builds; anything after ':' parses normally. */
            if (((key.type == TOK_ID && strcmp(key.id, "__proto__") == 0) ||
                 (key.type == TOK_STRING && key.str &&
                  m_string_eq_ascii(key.str, "__proto__"))) &&
                tok(c, 0).type == TOK_COLON) {
                if (protoFn)
                    cerror(key.pos,
                           "SyntaxError: '__proto__' may appear only once "
                           "in an object literal");
                adv(c); /* ':' */
                protoFn = compile_expr_function(c, tok(c, 0).pos,
                                                 FK_INIT, "__proto__ value", 0,0,
                                                 tok(c, 0).pos) + 1;
                protoPos = key.pos;
                free(key.id);
                Token sepP = adv(c);
                if (sepP.type == TOK_COMMA) { if (tok(c, 0).type == TOK_RBRACE) { adv(c); break; } continue; }
                if (sepP.type == TOK_RBRACE) break;
                cerror(sepP.pos, "expected ',' or '}' after __proto__");
            }
            uint32_t keyPool = pool_add(c, m_ptr_value(kstr));
            if (!building) emit(c, OP_CONST, keyPool, 0); /* key half of the pair */

            if (tok(c, 0).type == TOK_LPAREN) {
                /* method shorthand: `key(params) { body }` — a function
                 * expression value; this binds on invoke like any method.
                 * The closure takes the key's text as its name (node:
                 * `{ 5() {} }.5.name === '5'`; computed keys keep '' —
                 * the value is only known at runtime) */
                char* mname = NULL;
                if (key.type == TOK_ID) mname = xstrdup(key.id);
                else if (key.type == TOK_STRING) mname = m_str_utf8dup(key.str);
                else if (key.type == TOK_NUMBER)
                    mname = m_str_utf8dup(m_number_string(m_as_double(key.num)));
                uint32_t fnIdx = compile_expr_function(
                    c, tok(c, 0).pos, FK_METHOD,
                    mname ? mname : "", isAsyncObj,
                    oGenKind, oSpanPos);
                free(mname);
                emit(c, OP_CLOSURE, fnIdx, c->prog->functions[fnIdx].nUp);
            } else if (tok(c, 0).type == TOK_COLON) {
                adv(c);
                size_t valPos = tok(c, 0).pos;
                { int savedDel = c->deleteMode; c->deleteMode = 0; /* literal values are not delete targets */
                  parse_assignment(c);
                  c->deleteMode = savedDel; }
                /* spec NamedEvaluation: an anonymous function definition
                 * pairing with a static key takes the key as its name
                 * (`{ k: function () {} }` → k); computed keys do not */
                emit_infer_fn_name_top(c, valPos, NULL, keyPool);
            } else {
                /* shorthand: { name } == { name: name } */
                if (key.type != TOK_ID)
                    cerror(key.pos, "expected ':' after property key");
                if (is_reserved(key.id))
                    cerror(key.pos, "SyntaxError: '%s' is reserved", key.id);
                emit_identifier_read(c, key.id, key.pos);
            }

            if (building) emit(c, OP_OBJ_PUSH, keyPool, 0);
            else n++;

            if (key.type == TOK_ID) free(key.id);

            Token sep = adv(c);
            if (sep.type == TOK_ERROR) exit(1);
            if (sep.type == TOK_COMMA) {
                if (tok(c, 0).type == TOK_RBRACE) { adv(c); break; } /* trailing comma: consume the '}' */
                continue;
            }
            if (sep.type == TOK_RBRACE) break;
            cerror(sep.pos, "expected ',' or '}' in object literal");
        }
    } else {
        adv(c); /* '}' */
    }
    c->homeCtx = savedHomeCtx;
    (void)lb;
    if (!building) emit(c, OP_NEWOBJ, n, 0);
    /* accessors installed inline at their parse positions (above);
     * only the deferred __proto__ thunk remains here */
    if (protoFn) {
        uint32_t pf = protoFn - 1;
        (void)protoPos;
        emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
        emit(c, OP_CLOSURE, pf, c->prog->functions[pf].nUp);
        emit(c, OP_INVOKE, 0, 0);
        emit(c, OP_SET_OBJ_PROTO, 0, 0);
    }
}

/* array literal: [ expr, ...spread, , hole, expr ]
 * Fixed elements use the single-allocation fast path; the first `...`
 * freezes the accumulated values into an array (OP_NEWARR so far), and
 * the rest build element-by-element (append / ARR_SPREAD). */
static void parse_array_literal(Compiler* c, Token lb) {
    uint32_t n = 0;
    int building = 0; /* 1 after a spread converted us to builder mode */
    if (tok(c, 0).type != TOK_RBRACKET) {
        for (;;) {
            if (tok(c, 0).type == TOK_ELLIPSIS) {
                adv(c);
                if (!building) {
                    emit(c, OP_NEWARR, n, 0); /* freeze fixed elements */
                    n = 0;
                    building = 1;
                }
                { int savedDel = c->deleteMode; c->deleteMode = 0; /* spread is a value position */
                  parse_assignment(c);
                  c->deleteMode = savedDel; }
                emit(c, OP_ARR_SPREAD, 0, 0);
            } else if (building && (tok(c, 0).type == TOK_COMMA ||
                                     tok(c, 0).type == TOK_RBRACKET)) {
                /* hole inside builder mode: a real elision (spec) */
                emit(c, OP_CONST, pool_add(c, M_HOLE), 0);
                emit(c, OP_ARR_APPEND, 0, 0);
            } else if (tok(c, 0).type == TOK_COMMA || tok(c, 0).type == TOK_RBRACKET) {
                /* hole on the fixed path: [ , 1 ] or [ 1, , 2 ] */
                emit(c, OP_CONST, pool_add(c, M_HOLE), 0);
                n++;
            } else if (building) {
                { int savedDel = c->deleteMode; c->deleteMode = 0; /* elements are not delete targets */
                  parse_assignment(c);
                  c->deleteMode = savedDel; }
                emit(c, OP_ARR_APPEND, 0, 0);
            } else {
                { int savedDel = c->deleteMode; c->deleteMode = 0; /* elements are not delete targets */
                  parse_assignment(c);
                  c->deleteMode = savedDel; }
                n++;
            }

            Token sep = adv(c);
            if (sep.type == TOK_COMMA) {
                if (tok(c, 0).type == TOK_RBRACKET) {
                    adv(c); /* trailing comma: consume the ']' too */
                    break;
                }
                continue;
            }
            if (sep.type == TOK_RBRACKET) break;
            cerror(sep.pos, "expected ',' or ']' in array literal");
        }
    } else {
        adv(c); /* ']' */
    }
    (void)lb;
    if (!building) emit(c, OP_NEWARR, n, 0);
}

/* consume through the matching ')': the opening '(' is already consumed */
void skip_parens(Compiler* c) {
    int depth = 1;
    for (;;) {
        Token t = adv(c);
        if (t.type == TOK_ERROR) exit(1);
        if (t.id) free(t.id);
        if (t.type == TOK_EOF) cerror(t.pos, "unbalanced '('");
        if (t.type == TOK_LPAREN) depth++;
        else if (t.type == TOK_RPAREN) {
            depth--;
            if (depth == 0) return;
        }
    }
}

void skip_braces(Compiler* c) {
    int depth = 1;
    for (;;) {
        Token t = adv(c);
        if (t.type == TOK_ERROR) exit(1);
        if (t.type == TOK_EOF) cerror(t.pos, "unbalanced '{'");
        if (t.id) free(t.id);
        if (t.type == TOK_LBRACE) depth++;
        else if (t.type == TOK_RBRACE) {
            depth--;
            if (depth == 0) return;
        }
    }
}

/* the `async`-method cover-grammar lookahead shared by the
 * object and class member parsers. `async` [no LineTerminator] claims
 * the async path iff what follows is a PropertyName ('*' aside) and,
 * after the name (including a balanced [computed] key), the '(' that
 * opens the parameter list appears. Otherwise `async` itself is the
 * PropertyName (a shorthand / key / class field named async) and the
 * member parses with isAsync=0 — node's exact cover-grammar fallback,
 * probed: `{ async: 5 }`, `{ async() {} }`, `{ async, }`,
 * `{ async get() {} }` (an async method named get), `class C { async
 * = 5 }`, `class C { async }`. Non-destructive: the lexer and the
 * lookahead buffer are saved and restored. */
int async_name_claim_scan(Compiler* c) {
    Lexer saveLx = c->lx;
    Token saveBuf[4];
    size_t saveEnd[4];
    int saveT = c->tcount;
    size_t saveConsumed = c->lastConsumed;
    memcpy(saveBuf, c->buf, sizeof saveBuf);
    memcpy(saveEnd, c->lastEnd, sizeof saveEnd);
    int ok = 0;
    adv(c); /* 'async' */
    if (tok(c, 0).type == TOK_STAR) adv(c);
    Token nm = tok(c, 0);
    switch (nm.type) {
        case TOK_ID:
        case TOK_STRING:
        case TOK_NUMBER:
        case TOK_PNAME:
            ok = tok(c, 1).type == TOK_LPAREN;
            break;
        case TOK_LBRACKET:
            adv(c); /* '[' */
            {
                int depth = 1;
                for (;;) {
                    Token t2 = adv(c);
                    if (t2.type == TOK_EOF || t2.type == TOK_ERROR) break;
                    if (t2.type == TOK_LBRACKET) depth++;
                    else if (t2.type == TOK_RBRACKET) {
                        depth--;
                        if (depth == 0) {
                            ok = tok(c, 0).type == TOK_LPAREN;
                            break;
                        }
                    }
                }
            }
            break;
        default:
            break;
    }
    c->lx = saveLx;
    memcpy(c->buf, saveBuf, sizeof saveBuf);
    memcpy(c->lastEnd, saveEnd, sizeof saveEnd);
    c->tcount = saveT;
    c->lastConsumed = saveConsumed;
    return ok;
}

static void parse_primary(Compiler* c) {
    c->lastReadKind = 0;
    Token t = adv(c);
    switch (t.type) {
        case TOK_ERROR:
            exit(1);

        case TOK_PNAME:
            /* private names only exist as member keys or in `#x in o`
             * (handled by the relational arm) — anywhere else is a
             * SyntaxError: undeclared names report the missing-declaration
             * text, declared ones the "Unexpected identifier" shape (V8's
             * split, node-probed) */
            if (find_priv(c, t.id))
                cerror(t.pos, "SyntaxError: Unexpected identifier '%s'",
                       t.id);
            cerror(t.pos, "SyntaxError: Private field '%s' must be declared "
                          "in an enclosing class", t.id);

        case TOK_STRING:
            emit(c, OP_CONST, pool_add(c, m_ptr_value(t.str)), 0);
            return;

        case TOK_NUMBER:
            emit(c, OP_CONST, pool_add(c, t.num), 0);
            return;

        case TOK_TPL_END:
            /* template with no interpolations: a cooked string constant */
            if (t.cookedInvalid)
                cerror(t.pos, "SyntaxError: invalid escape in an untagged "
                              "template literal");
            emit(c, OP_CONST, pool_add(c, m_ptr_value(t.str)), 0);
            return;

        case TOK_REGEX: {
            /* the source and flags are compile-time constants — validate
             * the pattern right here, and emit a RegExp literal object */
            if (!t.str) cerror(t.pos, "internal: regex token without source");
            unsigned litFlags = 0;
            if (t.id) {
                /* + : g/i/m/s/y/u ship; v/d stay loudly out
                 * (the unicodeSets tier and the indices tier). Duplicate
                 * flags refuse exactly like the ctor. */
                unsigned seen = 0;
                for (const char* p = t.id; *p; p++) {
                    char f = *p;
                    if (f != 'i' && f != 'g' && f != 'm' && f != 's' &&
                        f != 'y' && f != 'u')
                        cerror(t.pos, "SyntaxError: regex flags beyond "
                                      "'g', 'i', 'm', 's', 'u' and 'y' are "
                                      "not in the Mikro profile");
                    unsigned bit = (f == 'i') ? 1u : (f == 'g') ? 2u :
                                   (f == 'm') ? 4u : (f == 's') ? 8u :
                                   (f == 'y') ? 16u : 32u;
                    if (seen & bit)
                        cerror(t.pos, "SyntaxError: Invalid flags supplied "
                                      "to RegExp constructor '%s'", t.id);
                    seen |= bit;
                    litFlags |= bit;
                }
            }
            size_t errAt = 0;
            char* reSrc = m_str_utf8dup(t.str);
            const char* verr = mre_validate(reSrc, strlen(reSrc),
                                            litFlags, &errAt);
            if (verr) {
                const char* msg = xstrdup(verr);
                free(reSrc);
                cerror(t.pos + errAt,
                       "SyntaxError: invalid regular expression: %s", msg);
            }
            free(reSrc);
            uint32_t srcIdx = pool_add(c, m_ptr_value(t.str));
            uint32_t flagIdx = pool_add(
                c, m_ptr_value(m_string_new(t.id ? t.id : "",
                                            t.id ? (uint32_t)strlen(t.id) : 0)));
            if (t.id) free(t.id);
            emit(c, OP_NEW_REGEXP, srcIdx, flagIdx);
            c->lastReadKind = 0; /* a value, but not a binding */
            return;
        }

        case TOK_TPL_TEXT: {
            /* template: text segments are string constants; interpolations
             * are expressions; OP_ADD is the coercing concatenation */
            if (t.cookedInvalid)
                cerror(t.pos, "SyntaxError: invalid escape in an untagged "
                              "template literal");
            MString* first = t.str;
            int empty = first->len == 0;
            if (!empty) {
                emit(c, OP_CONST, pool_add(c, m_ptr_value(first)), 0);
            } else {
                emit(c, OP_CONST, pool_add(c, m_ptr_value(m_string_new("", 0))), 0);
            }
            for (;;) {
                c->tplDepth++;
                { int savedDel = c->deleteMode; c->deleteMode = 0; /* interpolations are value positions */
                  parse_expression(c);
                  clear_ref_state(c);
                  c->deleteMode = savedDel; }
                c->tplDepth--;
                /* spec 13.2.8.5: each substitution is ToString'd (hint
                 * string — not the `+` default hint) before the concat */
                emit(c, OP_TO_STRING, 0, 0);
                emit(c, OP_ADD, 0, 0);
                clear_ref_state(c);
                Token seg = tok(c, 0);
                if (seg.type == TOK_TPL_TEXT) {
                    if (seg.cookedInvalid)
                        cerror(seg.pos, "SyntaxError: invalid escape in an "
                                        "untagged template literal");
                    adv(c);
                    emit(c, OP_CONST, pool_add(c, m_ptr_value(seg.str)), 0);
                    emit(c, OP_ADD, 0, 0);
                    continue;
                }
                if (seg.type == TOK_TPL_END) {
                    if (seg.cookedInvalid)
                        cerror(seg.pos, "SyntaxError: invalid escape in an "
                                        "untagged template literal");
                    adv(c);
                    emit(c, OP_CONST, pool_add(c, m_ptr_value(seg.str)), 0);
                    emit(c, OP_ADD, 0, 0);
                    return;
                }
                cerror(seg.pos, "SyntaxError: malformed template literal");
            }
        }

        case TOK_LPAREN: {
            if (arrow_probe(c, t.pos)) {
                uint32_t fnIdx = compile_expr_function(c, t.pos, FK_ARROW, "", 0,0, t.pos);
                emit(c, OP_CLOSURE, fnIdx, c->prog->functions[fnIdx].nUp);
                return;
            }
            int savedNullish = c->inNullishRhs;
            int savedNoCalls = c->noCalls;
            int savedDelete = c->deleteMode;
            c->inNullishRhs = 0; /* parens reset the no-mixing context */
            c->noCalls = 0;      /* ...and the `new`-callee call ban —
                                    calls inside the parens are ordinary */
            c->deleteMode = 0;   /* the parens' contents are not delete
                                    targets — Node 26 / V8 law: parens are
                                    reference-transparent only through
                                    nested parens; every other construct
                                    severs the reference. The enclosing
                                    delete arm re-consumes below. */
            c->refParenDepth++;
            parse_expression(c);
            c->refParenDepth--;
            c->inNullishRhs = savedNullish;
            c->noCalls = savedNoCalls;
            Token r = adv(c);
            if (r.type == TOK_ERROR) exit(1);
            if (r.type != TOK_RPAREN) cerror(r.pos, "expected ')'");
            Token nxt = tok(c, 0);
            int memberAhead = nxt.type == TOK_DOT || nxt.type == TOK_LBRACKET ||
                              nxt.type == TOK_OPTCHAIN;
            if (savedDelete && memberAhead) {
                /* the parens is the receiver of a member chain, not the
                 * operand of the delete — the reference being deleted
                 * lives at the chain's terminal member read. Drop the
                 * inner spill and re-arm deleteMode for it (`delete
                 * (void 0).x` throws on the undefined receiver at the
                 * DELETE_PROP, exactly like `delete undefined.x`) */
                c->refPending = 0;
                c->deleteMode = savedDelete;
                return;
            }
            if (savedDelete && c->refPending) {
                /* `delete (… )`: the parens is the operand — the
                 * spilled reference is deleted (spec: the operand's
                 * evaluation produced a Reference through parens) */
                emit(c, OP_DELETE_REF, 0, 0);
                clear_ref_state(c);
                c->deleteMode = 0; /* consumed by the parens */
                return;
            }
            if (savedDelete) {
                if (c->lastReadKind)
                    /* the contents were an IdentifierReference (local,
                     * upvalue, or dynamic global) — the early SyntaxError
                     * applies through parens */
                    cerror(t.pos, "SyntaxError: Delete of an unqualified "
                                  "identifier in strict mode.");
                /* a value operand: delete yields true (spec) */
                clear_ref_state(c);
                c->deleteMode = 0; /* consumed by the parens */
                emit(c, OP_POP, 0, 0); /* the evaluated operand */
                emit(c, OP_CONST, pool_add(c, M_TRUE), 0);
                return;
            }
            if (c->refPending) {
                /* a member read inside these parens spilled its
                 * receiver — the spill survives only through further
                 * parens (forwarded), or is consumed by the next
                 * token: a call '(' or a tagged template — spec
                 * Reference transparency (13.2.14). Anything else —
                 * operators, ',', control keywords, args — drops the
                 * spill silently (the operand stack never held the
                 * receiver; nothing to fold). */
                /* nested parens (forward) or top level (drop) — the
                 * next token decides only for calls and tagged
                 * templates; `memberAhead` was handled before entry */
                int refConsume = nxt.type == TOK_TPL_TEXT ||
                                 nxt.type == TOK_TPL_END ||
                                 (nxt.type == TOK_LPAREN && !c->noCalls) ||
                                 (nxt.type == TOK_OPTCHAIN &&
                                  tok(c, 1).type == TOK_LPAREN &&
                                  !c->noCalls);
                /* a '(' belonging to a `new` construct is the
                 * construct's argument list, not a receiver binding —
                 * the callee is constructed, not invoked with
                 * this=receiver, so it does not consume the spill.
                 * `?.(` after a parens consumes it too — an optional
                 * call is an invocation (the nullish short-circuit is
                 * emitted downstream; the receiver slot below the
                 * callee is what lets `(a?.b)?.()` bind this=a) */
                if (refConsume) {
                    emit(c, OP_INSERT_REF, 0, 0);
                    c->refPushedFromParens = 1;
                    if (nxt.type == TOK_OPTCHAIN)
                        c->chainHasBase = 1;
                    c->refPending = 0;
                } else if (c->refParenDepth > 0) {
                    /* nested parens: forward the pending spill — the
                     * enclosing parens decides (INSERT_REF,
                     * OP_DELETE_REF, or the final drop below) */
                } else {
                    /* top level in a value context: drop the spill */
                    c->refPending = 0;
                }
            }
            c->deleteMode = savedDelete;
            return;
        }

        case TOK_LBRACE:
            if (pattern_assign_probe(c, t.pos, TOK_LBRACE)) {
                /* cover grammar: expression-position `{...}` followed by
                 * '=' is a destructuring assignment target, never a
                 * literal — leaves store through their bindings (strict
                 * PutValue for undeclared names); the RHS value is the
                 * whole expression's value, per spec. parse_primary's
                 * `t = adv` already consumed the '{' */
                struct PNode* pat = parse_pattern_build(c, 1, 0);
                Token eq = adv(c);
                if (eq.type == TOK_ERROR) exit(1);
                if (eq.type != TOK_ASSIGN)
                    cerror(eq.pos, "internal: pattern probe desync on '='");
                parse_assignment(c); /* the pattern's source value */
                emit_pattern_assign(c, pat);
                pnode_free(pat);
                return;
            }
            parse_object_literal(c, t);
            return;

        case TOK_LBRACKET:
            if (pattern_assign_probe(c, t.pos, TOK_LBRACKET)) {
                /* `t = adv` already consumed the '[' */
                struct PNode* pat = parse_pattern_build(c, 0, 0);
                Token eq = adv(c);
                if (eq.type == TOK_ERROR) exit(1);
                if (eq.type != TOK_ASSIGN)
                    cerror(eq.pos, "internal: pattern probe desync on '='");
                parse_assignment(c);
                emit_pattern_assign(c, pat);
                pnode_free(pat);
                return;
            }
            parse_array_literal(c, t);
            return;

        case TOK_ID: {
            /* `import.meta` — synthesized per deviations §25: `url` is
             * file:// + argv[1], verbatim. Dynamic import() is split per
             * dynamic import: a literal builtin specifier compiles here to the
             * same registry lookup a static import makes (a settled
             * promise of the namespace at runtime); every other shape —
             * anything computed at runtime, non-builtin literals — is a
             * hard static error, never a runtime surprise. */
            if (strcmp(t.id, "import") == 0) {
                if (tok(c, 0).type == TOK_LPAREN) {
                    adv(c); /* '(' */
                    Token sp = adv(c);
                    if (sp.type != TOK_STRING)
                        cerror(sp.pos,
                               "SyntaxError: dynamic import is not in the "
                               "Mikro profile — only a single literal builtin "
                               "specifier is accepted (runtime-resolved "
                               "loading is out permanently)");
                    char* specA = m_str_utf8dup(sp.str);
                    int midx = m_module_index_n(specA, strlen(specA));
                    if (midx < 0) {
                        cerror(sp.pos,
                               "SyntaxError: '%s' is not a builtin module "
                               "(slice: node:fs, node:fs/promises, "
                               "node:path, node:crypto, node:url, node:os, "
                               "node:buffer, node:events, node:net, "
                               "node:http, node:https, node:http2, "
                               "node:tls, node:child_process, "
                               "node:dns, node:dns/promises)",
                               specA);
                    }
                    free(specA);
                    Token rp = adv(c);
                    if (rp.type != TOK_RPAREN)
                        cerror(rp.pos,
                               "SyntaxError: dynamic import takes exactly "
                               "one literal specifier");
                    free(t.id);
                    emit(c, OP_IMPORT_BUILTIN, (uint32_t)midx, 0);
                    c->lastReadKind = 0;
                    return;
                }
                if (tok(c, 0).type != TOK_DOT)
                    cerror(t.pos,
                           "SyntaxError: dynamic import is not in the Mikro profile "
                           "(import() needs a literal builtin specifier — "
                           "import.meta is the only other form)");
                adv(c); /* '.' */
                Token mt = adv(c);
                if (mt.type != TOK_ID || !mt.id || strcmp(mt.id, "meta") != 0) {
                    if (mt.id) free(mt.id);
                    cerror(mt.pos, "SyntaxError: expected 'meta' after 'import.'");
                }
                free(t.id);
                free(mt.id);
                emit(c, OP_IMPORT_META, 0, 0);
                c->lastReadKind = 0;
                return;
            }
            /* anonymous function expression — a peeked star sends the
             * genKind: `function* () {}` mints the sync face */
            if (strcmp(t.id, "function") == 0) {
                int fStar = tok(c, 0).type == TOK_STAR;
                uint32_t fnIdx = compile_expr_function(
                    c, t.pos, FK_EXPR, "", 0, fStar ? 1 : 0, t.pos);
                emit(c, OP_CLOSURE, fnIdx, c->prog->functions[fnIdx].nUp);
                return;
            }
            /* async function expression / async arrow expression
             * (t was consumed by adv above; the continuation is at 0) */
            if (strcmp(t.id, "async") == 0) {
                Token nx = tok(c, 0);
                /* spec: `async` [no LineTerminator here] — an escaped
                 * `async` is not the keyword either; both ways the
                 * expression is a bare `async` reference and ASI splits
                 * the statements (node 26: ReferenceError at runtime) */
                if (t.esc || nx.nlb)
                    goto plain_identifier_fallback;
                if (nx.type == TOK_ID && strcmp(nx.id, "function") == 0) {
                    /* the child re-lexes from 'function'; 'async' is the
                     * annotation, not a token it needs. A star after
                     * 'function' is the anonymous async generator:
                     * `async function* () {}` mints genKind 2 (the
                     * sync flavor's peek rides the site above) */
                    int aStar = tok(c, 1).type == TOK_STAR;
                    uint32_t fnIdx = compile_expr_function(
                        c, nx.pos, FK_EXPR, "", 1, aStar ? 2 : 0, t.pos);
                    emit(c, OP_CLOSURE, fnIdx,
                         c->prog->functions[fnIdx].nUp);
                    return;
                }
                if (nx.type == TOK_LPAREN && arrow_probe(c, nx.pos)) {
                    uint32_t fnIdx =
                        compile_expr_function(c, nx.pos, FK_ARROW, "", 1,0, t.pos);
                    emit(c, OP_CLOSURE, fnIdx,
                         c->prog->functions[fnIdx].nUp);
                    return;
                }
                if (nx.type == TOK_ID && !is_reserved(nx.id) &&
                    tok(c, 1).type == TOK_ARROW) {
                    uint32_t fnIdx =
                        compile_expr_function(c, nx.pos, FK_ARROW1, "", 1,0, t.pos);
                    emit(c, OP_CLOSURE, fnIdx,
                         c->prog->functions[fnIdx].nUp);
                    return;
                }
                cerror(t.pos,
                       "SyntaxError: 'async' must be followed by 'function' "
                       "or an arrow's parameter list");
            }
            if (strcmp(t.id, "super") == 0) {
                Token nx = tok(c, 0);
                if (nx.type == TOK_DOT || nx.type == TOK_LBRACKET) {
                    /* a super property reference. The receiver
                     * is always `this`; the lookup base is
                     * proto([[HomeObject]]) — resolved at run time.
                     * The member arms in parse_postfix_loop consume the
                     * [this, base] pair with the super opcode set. */
                    if (!c->superHome)
                        cerror(t.pos,
                               "SyntaxError: 'super' keyword unexpected here");
                    emit(c, OP_GET_THIS, 0, 0);
                    emit(c, OP_SUPER_BASE, 0, 0);
                    free(t.id);
                    c->superBase = 1;
                    return;
                }
                if (nx.type != TOK_LPAREN)
                    cerror(t.pos,
                           "SyntaxError: 'super' keyword unexpected here");
                if (!((c->isCtor && c->isDerived) || c->lexInDerivedCtor))
                    cerror(t.pos, "SyntaxError: 'super()' is only valid in "
                                  "derived class constructors (or their "
                                  "lexical arrows)");
                free(t.id);
                uint32_t spr = 0;
                uint32_t argc = parse_call_args(c, &spr);
                if (spr)
                    cerror(t.pos, "SyntaxError: spread in super() arguments "
                                  "is not in the Mikro profile");
                emit(c, OP_SUPER_CALL, argc, 0);
                /* spec: instance elements initialize immediately after the
                 * super constructor completes — private first (methods &
                 * accessors, then private fields), then the public fields */
                emit_private_prelude(c, c->ctorPrivMembers,
                                     c->nCtorPrivMembers);
                emit_field_prelude(c, c->ctorFields, c->nCtorFields,
                                   c->ctorPrivMembers, c->nCtorPrivMembers);
                c->lastReadKind = 0;
                return;
            }
plain_identifier_fallback:
            if (!is_read_reserved(t.id)) {
                Binding* b = find_binding(c, t.id);
                if (b) {
                    emit_binding_read(c, b, t.id);
                    c->lastReadKind = 1;
                    c->lastReadInfo = b->slot;
                    free(t.id);
                    return;
                }
                int up = resolve_upvalue(c, t.id);
                if (up >= 0) {
                    emit(c, OP_GET_UPVALUE, (uint32_t)up, 0);
                    c->lastReadKind = 2;
                    c->lastReadInfo = (uint32_t)up;
                    free(t.id);
                    return;
                }
            }
            if (strcmp(t.id, "true") == 0 || strcmp(t.id, "false") == 0 ||
                strcmp(t.id, "null") == 0 || strcmp(t.id, "undefined") == 0) {
                MValue lit = strcmp(t.id, "true") == 0    ? M_TRUE
                             : strcmp(t.id, "false") == 0 ? M_FALSE
                             : strcmp(t.id, "null") == 0  ? M_NULL
                                                          : M_UNDEFINED;
                free(t.id);
                emit(c, OP_CONST, pool_add(c, lit), 0);
                return;
            }
            if (strcmp(t.id, "this") == 0) {
                free(t.id);
                emit(c, OP_GET_THIS, 0, 0);
                return;
            }
            if (strcmp(t.id, "class") == 0) {
                /* class expression: `var PikoTable = class { … }` (esbuild's
                 * preferred shape) — dispatched before reserved-word checks */
                parse_class(c, 0, t.pos);
                return;
            }
            if (is_read_reserved(t.id))
                cerror(t.pos, "Unexpected reserved word '%s'", t.id);
            {
                /* global objects are real values: resolve by table index,
                 * and let the normal member protocol handle the rest */
                int gi = host_global_index(t.id);
                if (gi >= 0) {
                    free(t.id);
                    emit(c, OP_GET_GLOBAL, (uint32_t)gi, 0);
                    return;
                }
            }
            /* undeclared name: a ReferenceError at the execution point
             * (spec), catchable by live code — typeof never reaches
             * here (compiled to "undefined" upstream); postfix ++/--
             * arms off lastReadKind 3 */
            emit(c, OP_GET_GLOBAL_DYNAMIC,
                 pool_add(c, m_ptr_value(m_string_new(t.id,
                                        (uint32_t)strlen(t.id)))), 0);
            c->lastReadKind = 3;
            c->lastReadInfo = 0;
            free(t.id);
            return;
        }

        default:
            cerror(t.pos, "expected an expression");
    }
}

/* compound-assignment token -> arith opcode, or 0 */
static uint32_t compound_op(TokenType t) {
    switch (t) {
        case TOK_PLUSEQ:  return OP_ADD;
        case TOK_MINEQ:   return OP_SUB;
        case TOK_POWEQ:   return OP_POW;
        case TOK_AMPEQ:   return OP_BAND;
        case TOK_PIPEEQ:  return OP_BOR;
        case TOK_CARETEQ: return OP_BXOR;
        case TOK_SHLEQ:   return OP_SHL;
        case TOK_SHREQ:   return OP_SHR;
        case TOK_USHREQ:  return OP_USHR;
        case TOK_STAREQ: return OP_MUL;
        case TOK_SLASHEQ: return OP_DIV;
        case TOK_PCTEQ:   return OP_MOD;
        default: return 0;
    }
}
/* logical-assignment (&&=, ||=, ??=) — not an arith opcode, control
 * flow of its own; the assignment sites emit the branch inline */
static int is_logical_assign(TokenType t) {
    return t == TOK_ANDANDEQ || t == TOK_OROREQ || t == TOK_NULLISHEQ;
}
/* [.., v, "test"] already dup'd by the caller; emit the test's jump to
 * the short-circuit label. Returns the jump index to patch there. */
static uint32_t logical_test(Compiler* c, TokenType t) {
    if (t == TOK_NULLISHEQ) {
        emit(c, OP_IS_NULLISH, 0, 0); /* pops the test copy, pushes 0/1 */
        return emit(c, OP_JMP_IF_FALSE, 0, 0); /* not nullish -> skip */
    }
    /* &&=: assign iff truthy -> skip when falsy; ||=: skip when truthy */
    return emit(c, t == TOK_ANDANDEQ ? OP_JMP_IF_FALSE : OP_JMP_IF_TRUE, 0, 0);
}

/*
 * Postfix: member access and calls. The member protocol decides by one
 * token of lookahead after the member name (the clox trick — no re-parse,
 * no post-hoc bytecode surgery):
 * obj.m -> GET_PROP
 * obj.m(v) -> dup, GET_PROP, args, invoke [obj, fn, args] + this
 * obj.m = v -> parse v, SET_PROP (assignment is a value)
 * obj.m += v-> dup, GET_PROP, v, arith, SET_PROP
 * Bracket forms mirror this with GET/SET_INDEX and DUP2. One documented
 * deviation: bracket-invoked methods (`arr["push"](x)`) lose `this`.
 */
/* Template-site registry (spec 13.2.8.4 realm.[[TemplateMap]]); the
 * process is one realm, so sites live on the root Program and every
 * unit resolves against it (OP_TMPL_SITE). Sites are indexed in
 * emission order. */
static uint32_t tmpl_site_reserve(Compiler* c) {
    Program* p = c->prog;
    if (p->tmplSiteCount == p->tmplSiteCap) {
        uint32_t cap = p->tmplSiteCap ? p->tmplSiteCap * 2 : 8;
        TmplSite* np = realloc(p->tmplSites, sizeof(TmplSite) * cap);
        if (!np) m_fatal("out of memory");
        p->tmplSites = np;
        p->tmplSiteCap = cap;
    }
    TmplSite* st = &p->tmplSites[p->tmplSiteCount];
    memset(st, 0, sizeof(*st));
    st->cache = M_UNDEFINED;
    return p->tmplSiteCount++;
}

/* tagged template (spec 13.3.11). The caller has
 * already emitted the tag expression; stack on entry: [recv?, callee]
 * with chainHasBase marking a member-receiver under the callee. This
 * emits the template-object mint (OP_TMPL_SITE), then the substitutions
 * in source order (values stack above the mint), then the call — args
 * are [templateObject, ...subs] with the this-value from the reference,
 * exactly like o.m(...). */
static void emit_tagged_template_call(Compiler* c) {
    uint32_t siteIdx = tmpl_site_reserve(c);
    TmplSite* site = &c->prog->tmplSites[siteIdx];
    emit(c, OP_TMPL_SITE, siteIdx, 0);
    uint32_t segCount = 0;
    Token seg = tok(c, 0); /* = t: the first segment, unconsumed */
    for (;;) {
        if (segCount >= TMPL_SITE_MAX)
            cerror(seg.pos, "SyntaxError: too many substitutions in one "
                            "template literal (profile bound)");
        site->cooked[segCount] = seg.cookedInvalid ? M_UNDEFINED
                                                   : (seg.str ? m_ptr_value(seg.str)
                                                               : M_UNDEFINED);
        site->raw[segCount] = m_ptr_value(seg.rawStr);
        seg.str = NULL;
        seg.rawStr = NULL; /* ownership moves into the site */
        segCount++;
        if (seg.type == TOK_TPL_END) { adv(c); break; }
        /* the substitution value stacks above the template object */
        adv(c); /* the TOK_TPL_TEXT */
        c->tplDepth++;
        { int savedDel = c->deleteMode; c->deleteMode = 0; /* interpolations are value positions */
          parse_expression(c);
          clear_ref_state(c);
          c->deleteMode = savedDel; }
        c->tplDepth--;
        seg = tok(c, 0);
        if (seg.type != TOK_TPL_TEXT && seg.type != TOK_TPL_END)
            cerror(seg.pos, "SyntaxError: malformed template literal");
    }
    site->count = segCount;
    int optional = c->optChainNext;
    c->optChainNext = 0;
    (void)optional; /* the '?.' jump machinery handles the nullish case;
                     * the call law is the member-receiver law alone */
    /* arguments are [templateObject, ...subs] — segCount counts the
     * segments (subs + 1), so it is the argument count */
    uint32_t argc = segCount;
    if (c->refPushed) {
        /* a parenthesized tag reference kept its receiver */
        c->refPushed--;
        emit(c, OP_INVOKE, argc, 0);
    } else if (c->chainHasBase)
        emit(c, OP_INVOKE, argc, 0);
    else
        emit(c, OP_CALL, argc, 0);
    c->chainHasBase = 0;
    clear_ref_state(c);
}

/* the postfix chain — member/call/++ continuations. Split out of
 * parse_postfix because `new` re-enters it after its construct: the
 * constructed value is postfix-addressable (`new C().m();` per spec) */
static void parse_postfix_loop(Compiler* c) {
    /* nested chains (bracket keys, call arguments inside an optional
     * chain) must not eat this chain's pending '?.' jumps: record where
     * our own entries begin and patch only that suffix at exit */
    uint32_t optBase = c->optEndCount;
    uint32_t depthBase = c->optChainDepth;
    int baseBase = c->chainHasBase;
    int maySpillBase = c->optRefMaySpill;
    int deleteBase = c->optDeleteMaySkip;
    int refPushedBase = c->refPushed; /* the enclosing chain's pending
                             parens hand-off — preserved while this
                             chain runs; restored at the epilogue   */
    c->refPushed = c->refPushedFromParens; /* claim this chain's
                             parens hand-off (a chain with none owns
                             zero — the enclosing hand-off is not
                             this chain's to consume)                */
    c->refPushedFromParens = 0;
    c->chainHasBase = 0;
    c->optRefMaySpill = 0;
    c->optDeleteMaySkip = 0;

    for (;;) {
        Token t = tok(c, 0);

        if (t.type == TOK_TPL_TEXT || t.type == TOK_TPL_END) {
            /* A tpl token in postfix position after an expression is a
             * template head iff it was produced by a backtick — a token
             * produced by an interpolation's closing '}' continues the
             * enclosing template and is never a tag (the only ambiguous
             * point; the grammar decides it lexically). */
            if (t.contTpl) {
                /* the enclosing template continuation — not a tag; */
                /* no arm below matches a tpl token, so the chain */
                /* breaks and the template compiler takes the token */
            } else if (c->optChainDepth > 0)
                /* spec 13.3.10/13.3.11: a template may not continue an
                 * optional chain */
                cerror(t.pos, "SyntaxError: Invalid tagged template on "
                              "optional chain");
            else {
                /* tagged template (spec 13.3.11) — consumes the whole
                 * template; the call's value is the chain's value */
                emit_tagged_template_call(c);
                continue;
            }
        }

        if (t.type == TOK_OPTCHAIN) {
            /* `a?.b`: if `a` is nullish the whole chain yields undefined.
             * [receiver] dup IS_NULLISH -> falsy path keeps receiver, nullish
             * path pops it, pushes undefined, jumps to the chain end. */
            emit(c, OP_DUP, 0, 0);
            emit(c, OP_IS_NULLISH, 0, 0);
            uint32_t jFalse = emit(c, OP_JMP_IF_FALSE, 0, 0);
            emit(c, OP_POP, 0, 0); /* drop the checked copy */
            if (c->chainHasBase || c->refPushed)
                /* member receiver below the callee — chainHasBase is
                 * zeroed at chain entry (between the parens and the
                 * '?.' the entry reset erases the parens' hand-off);
                 * refPushed is the durable signal that INSERT_REF
                 * installed a receiver below the callee */
                emit(c, OP_POP, 0, 0); /* member receiver below the callee */
            emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
            if (c->optEndCount >= 16)
                m_fatal("too many ?. in one chain (profile bound)");
            c->optEnd[c->optEndCount++] = emit(c, OP_JMP, 0, 0);
            patch_jump(c, jFalse);
            adv(c); /* consume '?.' */
            c->optChainNext = 1; /* the member may follow without '.' */
            c->optChainDepth++;
            c->lastReadKind = 0;
            {
                Token nx = tok(c, 0);
                if (nx.type == TOK_ID) {
                    /* `?.name` — handled by the member branch */
                } else if (nx.type == TOK_PNAME) {
                    /* `?.#x` — the private member branch */
                } else if (nx.type == TOK_LBRACKET) {
                    /* `?.[expr]` — handled by the bracket branch */
                } else if (nx.type == TOK_LPAREN) {
                    /* `?.()` — optional call: the lparen branch sees the
                     * pending '?.' via optChainNext and emits invoke/call
                     * (the null-check above already handles the nullish
                     * case, so the arguments are never evaluated there) */
                } else {
                    cerror(nx.pos,
                           "SyntaxError: '?.' must be followed by a "
                           "property name or '['");
                }
            }
            continue;
        }

        if ((t.type == TOK_PLUSPLUS || t.type == TOK_MINUSMINUS) && !t.nlb) {
            if (c->lastReadKind == 0)
                cerror(t.pos,
                       "SyntaxError: '--/++' target is not a binding (profile: "
                       "identifiers or member property postfix)");
            int dec = (t.type == TOK_MINUSMINUS);
            uint32_t kind = c->lastReadKind, info = c->lastReadInfo;
            adv(c);
            if (kind == 3) {
                /* an undeclared-name read: the pushed GET throws at the
                 * execution point — the increment is unreachable */
                c->lastReadKind = 0;
                continue;
            }
            /* x++ with [old] already emitted by the identifier read:
             * GET, 1, arith, set -> value is the original one, per spec.
             * a const target refuses at compile time (law);
             * the engine-minted class-name binding throws at run time */
            uint32_t clsNamePool = UINT32_MAX;
            if (kind == 1) {
                Binding* b = &c->locals[info];
                const char* bn = b->name ? b->name : "?";
                if (b->isConst && b->isClassName)
                    clsNamePool = pool_add(c, m_ptr_value(m_string_new(
                        bn, (uint32_t)strlen(bn))));
                else if (b->isConst)
                    cerror(t.pos, "TypeError: Assignment to constant variable '%s'",
                           bn);
            } else {
                const char* nm = c->prog->functions[c->defIdx].up[info].name;
                int cq = const_through_chain(c, nm);
                if (cq == 1)
                    cerror(t.pos, "TypeError: Assignment to constant variable '%s'",
                           nm);
                if (cq == 2)
                    clsNamePool = pool_add(c, m_ptr_value(m_string_new(
                        nm, (uint32_t)strlen(nm))));
            }
            emit(c, kind == 1 ? OP_GET_LOCAL : OP_GET_UPVALUE, info, 0);
            /* ToNumber first (×1 forces it — strings and wrappers must
             * add numerically, never concatenate) */
            emit(c, OP_CONST, pool_add(c, m_number_value(1.0)), 0);
            emit(c, OP_MUL, 0, 0);
            emit(c, OP_CONST, pool_add(c, m_number_value(1.0)), 0);
            emit(c, dec ? OP_SUB : OP_ADD, 0, 0);
            if (clsNamePool != UINT32_MAX) emit(c, OP_CONST_ASSIGN_THROW, clsNamePool, 0);
            else emit(c, kind == 1 ? OP_SET_LOCAL : OP_SET_UPVALUE, info, 0);
            emit(c, OP_POP, 0, 0); /* [old, new] -> [old]: postfix value */
            /* spec 11.3.1/11.3.2: postfix yields ToNumber(old), never the
             * raw referent — a wrapper local must print the number, not
             * the wrapper (node-pinned). -0 survives a subtraction. */
            emit(c, OP_CONST, pool_add(c, m_number_value(0.0)), 0);
            emit(c, OP_SUB, 0, 0); /* [old] -> [ToNumber(old)] */
            c->lastReadKind = 0;
            continue;
        }

        if (c->superBase &&
            (t.type == TOK_DOT || t.type == TOK_LBRACKET)) {
            /* the stack holds [this, base] for a super reference — the
             * super opcode set consumes it */
            uint32_t key = UINT32_MAX;   /* dot arm pool index */
            Token afterS;
            if (t.type == TOK_DOT) {
                adv(c); /* consume '.' */
                c->optChainNext = 0;
                Token name = adv(c);
                if (name.type == TOK_PNAME)
                    cerror(name.pos,
                           "SyntaxError: Unexpected private field");
                if (name.type != TOK_ID)
                    cerror(name.pos, "expected property name");
                MString* s0 = m_string_new(name.id,
                                           (uint32_t)strlen(name.id));
                free(name.id);
                key = pool_add(c, m_ptr_value(s0));
            } else {
                adv(c); /* consume '[' */
                c->optChainNext = 0;
                int savedDel = c->deleteMode;
                int savedPre = c->prefixUpdate;
                int savedSup = c->superBase;
                c->deleteMode = 0;
                c->prefixUpdate = 0;
                c->superBase = 0; /* the key is a normal expression —
                    its own member chain must not be eaten by the super
                    arms (`super['a'.toLowerCase()]`); a nested super
                    inside the key sets/clears it independently */
                parse_expression(c); /* the computed key */
                c->deleteMode = savedDel;
                c->prefixUpdate = savedPre;
                c->superBase = savedSup;
                Token rb = adv(c);
                if (rb.type != TOK_RBRACKET)
                    cerror(rb.pos, "expected ']'");
            }

            /* delete of a super reference: spec ReferenceError, always */
            if (c->deleteMode) {
                Token delafter = tok(c, 0);
                if (delafter.type != TOK_DOT &&
                    delafter.type != TOK_LBRACKET) {
                    emit(c, OP_THROW_REF_SUPER, 0, 0);
                    c->deleteMode = 0;
                    c->superBase = 0;
                    c->chainHasBase = 0;
                    c->lastReadKind = 0;
                    continue;
                }
            }
            afterS = tok(c, 0);
            /* prefix update terminal: ++super.x / ++super[k] */
            if (c->prefixUpdate && afterS.type != TOK_DOT &&
                afterS.type != TOK_LBRACKET && afterS.type != TOK_LPAREN &&
                !c->optChainDepth) {
                if (key != UINT32_MAX)
                    emit(c, OP_SUPER_INC_NEW, key,
                         c->prefixUpdate < 0 ? 1 : 0);
                else
                    emit(c, OP_SUPER_INDEX_INC_NEW,
                         c->prefixUpdate < 0 ? 1 : 0, 0);
                c->prefixUpdate = 0;
                c->superBase = 0;
                c->chainHasBase = 0;
                c->lastReadKind = 0;
                continue;
            }
            if (afterS.type == TOK_LPAREN && !c->noCalls &&
                c->optChainDepth == 0) {
                /* super.m(...) / super[m](...) — keep the receiver
                 * below the callee: [this, callee], and the TOK_LPAREN
                 * arm sees chainHasBase==1 and emits OP_INVOKE */
                if (key != UINT32_MAX) emit(c, OP_SUPER_GET, key, 1);
                else emit(c, OP_SUPER_INDEX_GET, 0, 1);
                c->chainHasBase = 1;
                c->superBase = 0;
                c->lastReadKind = 0;
                continue;
            }
            if ((afterS.type == TOK_PLUSPLUS ||
                 afterS.type == TOK_MINUSMINUS) && !afterS.nlb) {
                adv(c);
                if (key != UINT32_MAX)
                    emit(c, OP_SUPER_INC, key,
                         afterS.type == TOK_MINUSMINUS ? 1 : 0);
                else
                    emit(c, OP_SUPER_INDEX_INC,
                         afterS.type == TOK_MINUSMINUS ? 1 : 0, 0);
                c->superBase = 0;
                c->chainHasBase = 0;
                c->lastReadKind = 0;
                continue;
            }
            if (afterS.type == TOK_ASSIGN) {
                if (c->optChainDepth > 0)
                    cerror(afterS.pos,
                           "SyntaxError: assignment through '?.' is not in "
                           "the Mikro profile (use an explicit null check)");
                adv(c);
                parse_assignment(c);
                if (key != UINT32_MAX) emit(c, OP_SUPER_SET, key, 0);
                else emit(c, OP_SUPER_INDEX_SET, 0, 0);
                c->superBase = 0;
                c->chainHasBase = 0;
                continue;
            }
            if (compound_op(afterS.type)) {
                if (c->optChainDepth > 0)
                    cerror(afterS.pos,
                           "SyntaxError: assignment through '?.' is not in "
                           "the Mikro profile (use an explicit null check)");
                adv(c);
                if (key != UINT32_MAX) {
                    emit(c, OP_DUP2, 0, 0);
                    emit(c, OP_SUPER_GET, key, 0);
                } else {
                    emit(c, OP_SUPER_INDEX_GET, 0, 2);
                }
                parse_assignment(c);
                emit(c, compound_op(afterS.type), 0, 0);
                if (key != UINT32_MAX) emit(c, OP_SUPER_SET, key, 0);
                else emit(c, OP_SUPER_INDEX_SET, 0, 0);
                c->superBase = 0;
                c->chainHasBase = 0;
                continue;
            }
            if (is_logical_assign(afterS.type)) {
                if (c->optChainDepth > 0)
                    cerror(afterS.pos,
                           "SyntaxError: assignment through '?.' is not in "
                           "the Mikro profile (use an explicit null check)");
                adv(c);
                if (key != UINT32_MAX) {
                    emit(c, OP_DUP2, 0, 0);
                    emit(c, OP_SUPER_GET, key, 0);
                } else {
                    emit(c, OP_SUPER_INDEX_GET, 0, 2);
                }
                /* [this, base[, key], v] — ctx = 2 (dot) or 3 (index) */
                emit(c, OP_DUP, 0, 0);
                uint32_t j = logical_test(c, afterS.type);
                emit(c, OP_POP, 0, 0); /* [this, base[, key]] */
                parse_assignment(c);
                if (key != UINT32_MAX) emit(c, OP_SUPER_SET, key, 0);
                else emit(c, OP_SUPER_INDEX_SET, 0, 0);
                uint32_t jEnd = emit(c, OP_JMP, 0, 0);
                patch_jump(c, j);
                emit(c, OP_POP_BELOW, key != UINT32_MAX ? 2 : 3, 0);
                patch_jump(c, jEnd);
                c->superBase = 0;
                c->chainHasBase = 0;
                continue;
            }
            if ((afterS.type == TOK_TPL_TEXT || afterS.type == TOK_TPL_END) &&
                !afterS.contTpl && !c->noCalls) {
                /* a tagged template: super.m`...` — same keep-receiver
                 * layout as a member tag */
                if (key != UINT32_MAX) emit(c, OP_SUPER_GET, key, 1);
                else emit(c, OP_SUPER_INDEX_GET, 0, 1);
                c->chainHasBase = 1;
                c->superBase = 0;
                c->lastReadKind = 0;
                continue;
            }
            if (afterS.type == TOK_OPTCHAIN && tok(c, 1).type == TOK_LPAREN &&
                !c->noCalls) {
                /* `super.m?.(` — optional call through the member:
                 * the null-check rides TOK_OPTCHAIN's arm */
                if (key != UINT32_MAX) emit(c, OP_SUPER_GET, key, 1);
                else emit(c, OP_SUPER_INDEX_GET, 0, 1);
                c->chainHasBase = 1;
                c->superBase = 0;
                c->lastReadKind = 0;
                continue;
            }
            /* the plain read/load */
            if (key != UINT32_MAX) emit(c, OP_SUPER_GET, key, 0);
            else emit(c, OP_SUPER_INDEX_GET, 0, 0);
            c->superBase = 0;
            c->chainHasBase = 0;
            c->lastReadKind = 0;
            continue;
        }

        if (t.type == TOK_DOT ||
            (c->optChainNext && (t.type == TOK_ID || t.type == TOK_PNAME))) {
            if (t.type == TOK_DOT) adv(c); /* consume '.' */
            c->optChainNext = 0;
            Token name = adv(c);
            if (name.type == TOK_PNAME) {
                /* a private member read/write: `.#x` — the brand check
                 * happens in the VM (own hidden slot) */
                const PrivDef* pd = find_priv(c, name.id);
                if (!pd)
                    cerror(name.pos, "SyntaxError: Private field '%s' must "
                                     "be declared in an enclosing class",
                            name.id);
                uint32_t pid = pd->id;
                uint32_t who = pool_add(c,
                    m_ptr_value(m_string_new(name.id,
                                             (uint32_t)strlen(name.id))));
                free(name.id);
                Token afterP = tok(c, 0);
                if (c->prefixUpdate && afterP.type != TOK_DOT &&
                    afterP.type != TOK_LBRACKET && afterP.type != TOK_LPAREN &&
                    !c->optChainDepth) {
                    emit(c, OP_INC_PRIV_NEW, pid,
                         who | (c->prefixUpdate < 0 ? 0x80000000u : 0));
                    c->prefixUpdate = 0;
                    c->chainHasBase = 0;
                    c->lastReadKind = 0;
                    continue;
                }
                if (c->deleteMode && afterP.type != TOK_DOT &&
                    afterP.type != TOK_LBRACKET)
                    cerror(afterP.pos,
                           "SyntaxError: Private fields can not be deleted");
                if (afterP.type == TOK_LPAREN && !c->noCalls) {
                    emit(c, OP_DUP, 0, 0);
                    emit(c, OP_GET_PRIV, pid, who);
                    uint32_t spr = 0;
                    uint32_t argc = parse_call_args(c, &spr);
                    if (spr) emit(c, OP_INVOKE_SPREAD, argc, spr);
                    else emit(c, OP_INVOKE, argc, 0);
                    c->chainHasBase = 0;
                    clear_ref_state(c);    /* a call is a value — never a reference */
                } else if ((afterP.type == TOK_PLUSPLUS ||
                            afterP.type == TOK_MINUSMINUS) && !afterP.nlb) {
                    adv(c);
                    emit(c, OP_INC_PRIV, pid,
                         who | (afterP.type == TOK_MINUSMINUS
                                ? 0x80000000u : 0));
                } else if (afterP.type == TOK_ASSIGN) {
                    if (c->optChainDepth > 0)
                        cerror(afterP.pos,
                               "SyntaxError: assignment through '?.' is not "
                               "in the Mikro profile (use an explicit null "
                               "check)");
                    adv(c);
                    parse_assignment(c);
                    emit(c, OP_SET_PRIV, pid, who);
                } else if (compound_op(afterP.type)) {
                    if (c->optChainDepth > 0)
                        cerror(afterP.pos,
                               "SyntaxError: assignment through '?.' is "
                               "not in the Mikro profile (use an explicit "
                               "null check)");
                    adv(c);
                    emit(c, OP_DUP, 0, 0);
                    emit(c, OP_GET_PRIV, pid, who);
                    parse_assignment(c);
                    emit(c, compound_op(afterP.type), 0, 0);
                    emit(c, OP_SET_PRIV, pid, who);
                } else if (is_logical_assign(afterP.type)) {
                    if (c->optChainDepth > 0)
                        cerror(afterP.pos,
                               "SyntaxError: assignment through '?.' is "
                               "not in the Mikro profile (use an explicit "
                               "null check)");
                    adv(c);
                    emit(c, OP_DUP, 0, 0);
                    emit(c, OP_GET_PRIV, pid, who);
                    /* [obj, v] */
                    emit(c, OP_DUP, 0, 0);
                    uint32_t jP = logical_test(c, afterP.type);
                    emit(c, OP_POP, 0, 0); /* [obj] */
                    parse_assignment(c);
                    emit(c, OP_SET_PRIV, pid, who);
                    uint32_t jEndP = emit(c, OP_JMP, 0, 0);
                    patch_jump(c, jP);
                    emit(c, OP_POP_BELOW, 1, 0);
                    patch_jump(c, jEndP);
                } else if (afterP.type == TOK_OPTCHAIN &&
                           tok(c, 1).type == TOK_LPAREN && !c->noCalls) {
                    /* `o.#m?.(` — keep the receiver below the callee */
                    emit(c, OP_DUP, 0, 0);
                    emit(c, OP_GET_PRIV, pid, who);
                    c->chainHasBase = 1;
                } else {
                    emit(c, OP_GET_PRIV, pid, who);
                    c->chainHasBase = 0;
                }
                continue;
            }
            if (name.type != TOK_ID) cerror(name.pos, "expected property name");
            MString* s = m_string_new(name.id, (uint32_t)strlen(name.id));
            free(name.id);
            uint32_t key = pool_add(c, m_ptr_value(s));

            Token after = tok(c, 0);
            if (c->prefixUpdate && after.type != TOK_DOT &&
                after.type != TOK_LBRACKET && after.type != TOK_LPAREN &&
                !c->optChainDepth) {
                /* terminal member of a prefix update: read-modify-write
                 * pushing the new value (--o.p evaluates to p∓1) */
                emit(c, OP_INC_PROP_NEW, key, c->prefixUpdate < 0 ? 1 : 0);
                clear_ref_state(c); /* assignment/update produces a value */
                c->prefixUpdate = 0;
                c->chainHasBase = 0;
                c->lastReadKind = 0;
                continue;
            }
            if (c->deleteMode && after.type != TOK_DOT &&
                after.type != TOK_LBRACKET &&
                after.type != TOK_LPAREN && after.type != TOK_TPL_TEXT &&
                after.type != TOK_TPL_END && after.type != TOK_OPTCHAIN &&
                after.type != TOK_ASSIGN && !compound_op(after.type) &&
                !is_logical_assign(after.type) &&
                after.type != TOK_PLUSPLUS && after.type != TOK_MINUSMINUS) {
                /* terminal member of a delete operand: remove, push bool.
                 * The excluded successors consume or continue the member —
                 * a call '(' or a tagged template turns it into a value
                 * (`delete o.m()` is delete-of-a-call-result, never a
                 * delete of the method), '=', compound ops, ++/-- are
                 * assignment contexts (the operand is the assigned or
                 * updated value) — the delete arm's tail yields true */
                emit(c, OP_DELETE_PROP, key, 0);
                if (c->optChainDepth > 0) c->optDeleteMaySkip = 1;
                c->deleteMode = 0;
                c->chainHasBase = 0;
                c->lastReadKind = 0;
                continue;
            }
            if (after.type == TOK_LPAREN && !c->noCalls) {
                /* noCalls: a `new` parse — the '(' belongs to the
                 * construct, never to an invocation */
                emit(c, OP_DUP, 0, 0);
                emit(c, OP_GET_PROP, key, 0);
                uint32_t spr = 0;
                uint32_t argc = parse_call_args(c, &spr);
                if (spr) emit(c, OP_INVOKE_SPREAD, argc, spr);
                else emit(c, OP_INVOKE, argc, 0);
                c->chainHasBase = 0;   /* call result: no receiver */
                clear_ref_state(c);    /* a call is a value — never a reference */
                clear_ref_state(c);    /* a call is a value — never a reference */
            } else if ((after.type == TOK_PLUSPLUS ||
                        after.type == TOK_MINUSMINUS) && !after.nlb) {
                adv(c);
                emit(c, OP_INC_PROP, key, after.type == TOK_MINUSMINUS ? 1 : 0);
                clear_ref_state(c); /* assignment/update produces a value */
            } else if (after.type == TOK_ASSIGN) {
                if (c->optChainDepth > 0)
                    cerror(after.pos,
                           "SyntaxError: assignment through '?.' is not in "
                           "the Mikro profile (use an explicit null check)");
                adv(c);
                parse_assignment(c);
                emit(c, OP_SET_PROP, key, 0);
                clear_ref_state(c); /* assignment/update produces a value */
            } else if (compound_op(after.type)) {
                if (c->optChainDepth > 0)
                    cerror(after.pos,
                           "SyntaxError: assignment through '?.' is not in "
                           "the Mikro profile (use an explicit null check)");
                adv(c);
                emit(c, OP_DUP, 0, 0);
                emit(c, OP_GET_PROP, key, 0);
                parse_assignment(c);
                emit(c, compound_op(after.type), 0, 0);
                emit(c, OP_SET_PROP, key, 0);
                clear_ref_state(c); /* assignment/update produces a value */
            } else if (is_logical_assign(after.type)) {
                if (c->optChainDepth > 0)
                    cerror(after.pos,
                           "SyntaxError: assignment through '?.' is not in "
                           "the Mikro profile (use an explicit null check)");
                adv(c);
                emit(c, OP_DUP, 0, 0);
                emit(c, OP_GET_PROP, key, 0);
                /* [o, v] */
                emit(c, OP_DUP, 0, 0);
                uint32_t jM = logical_test(c, after.type);
                emit(c, OP_POP, 0, 0); /* [o] */
                parse_assignment(c);
                emit(c, OP_SET_PROP, key, 0);
                uint32_t jEndM = emit(c, OP_JMP, 0, 0);
                patch_jump(c, jM);
                emit(c, OP_POP_BELOW, 1, 0);
                patch_jump(c, jEndM);
                clear_ref_state(c); /* assignment/update produces a value */
            } else if ((after.type == TOK_TPL_TEXT || after.type == TOK_TPL_END) &&
                       !after.contTpl &&
                       !c->noCalls) {
                /* a tagged template in member position — the template arm
                 * INVOKEs it: the this-binding follows the member-call law
                 * (dup keeps the receiver under the callee). Without this
                 * the generic arm would OP_CALL with this=undefined. A
                 * contTpl token is the template-continuation of the
                 * enclosing template — never a tag */
                emit(c, OP_DUP, 0, 0);
                emit(c, OP_GET_PROP, key, 0);
                c->chainHasBase = 1;
            } else if (after.type == TOK_OPTCHAIN && tok(c, 1).type == TOK_LPAREN &&
                       !c->noCalls) {
                /* `obj.method?.(` — keep a receiver below the callee for
                 * invoke, mirroring the direct-call dup */
                emit(c, OP_DUP, 0, 0);
                emit(c, OP_GET_PROP, key, 0);
                c->chainHasBase = 1;
            } else if (after.type == TOK_RPAREN && c->refParenDepth > 0) {
                /* a parenthesized reference — spill the receiver into
                 * the VM's refBase for the enclosing ')' to decide
                 * (spec Reference transparency, 13.2.14). Inside an
                 * optional chain the spill is runtime-conditional
                 * (the nullish path skips the read) — the chain end
                 * lays down an OP_CLEAR_REF pad for it */
                emit(c, OP_SPILL_BASE, 0, 0);
                emit(c, OP_STASH_KEY, key, 0);
                c->refPending = 1;
                if (c->optChainDepth > 0) c->optRefMaySpill = 1;
                emit(c, OP_GET_PROP, key, 0);
                c->chainHasBase = 0;
            } else {
                emit(c, OP_GET_PROP, key, 0);
                c->chainHasBase = 0;   /* receiver consumed by the read */
            }
            continue;
        }

        if (t.type == TOK_LBRACKET) {
            c->optChainNext = 0;
            adv(c);
            /* the key is a value position: the enclosing delete/prefix-update
             * flags must not leak into member chains inside it (* `delete o[a.b]` consumed the flag at a.b's terminal and deleted
             * the wrong property — the wk-symbol case `delete o[Symbol.toStringTag]`
             * deleted Symbol.toStringTag off the Symbol global). Parens stay
             * reference-transparent (delete (o.b) deletes o.b) — this scoping
             * is confined to the key subtree */
            int savedDel = c->deleteMode;
            int savedPre = c->prefixUpdate;
            c->deleteMode = 0;
            c->prefixUpdate = 0;
            parse_expression(c); /* key */
            c->deleteMode = savedDel;
            c->prefixUpdate = savedPre;
            Token rb = adv(c);
            if (rb.type != TOK_RBRACKET) cerror(rb.pos, "expected ']'");

            if (c->deleteMode) {
                Token delafter = tok(c, 0);
                if (delafter.type != TOK_DOT && delafter.type != TOK_LBRACKET &&
                    delafter.type != TOK_LPAREN && delafter.type != TOK_TPL_TEXT &&
                    delafter.type != TOK_TPL_END && delafter.type != TOK_OPTCHAIN &&
                    delafter.type != TOK_ASSIGN && !compound_op(delafter.type) &&
                    !is_logical_assign(delafter.type) &&
                    delafter.type != TOK_PLUSPLUS && delafter.type != TOK_MINUSMINUS) {
                    /* the excluded successors consume/continue the member
                     * — see the dot terminal's law */
                    emit(c, OP_DELETE_INDEX, 0, 0);
                    if (c->optChainDepth > 0) c->optDeleteMaySkip = 1;
                    c->deleteMode = 0;
                    c->chainHasBase = 0;
                    c->lastReadKind = 0;
                    continue;
                }
            }
            {
                Token spillAf = tok(c, 0);
                if (spillAf.type == TOK_RPAREN && c->refParenDepth > 0) {
                    /* parens transparency: spill [receiver, key] — the
                     * enclosing ')' decides (INSERT_REF, OP_DELETE_REF,
                     * or a drop). The key stays on the stack for the
                     * ordinary GET_INDEX read. Inside an optional chain
                     * the chain end disarms the spill for the nullish
                     * path (OP_CLEAR_REF pad) */
                    emit(c, OP_SPILL_BASE, 1, 0);
                    emit(c, OP_STASH_KEY_STACK, 0, 0);
                    emit(c, OP_GET_INDEX, 0, 0);
                    c->refPending = 1;
                    if (c->optChainDepth > 0) c->optRefMaySpill = 1;
                    c->chainHasBase = 0;
                    continue;
                }
            }
            Token after = tok(c, 0);
            if (c->prefixUpdate && after.type != TOK_DOT &&
                after.type != TOK_LBRACKET && after.type != TOK_LPAREN &&
                !c->optChainDepth) {
                /* terminal bracket of a prefix update (--o[k]): the new
                 * value is the expression value, per spec */
                emit(c, OP_INC_INDEX_NEW, c->prefixUpdate < 0 ? 1 : 0, 0);
                clear_ref_state(c); /* assignment/update produces a value */
                c->prefixUpdate = 0;
                c->chainHasBase = 0;
                c->lastReadKind = 0;
                continue;
            }
            if (after.type == TOK_LPAREN && !c->noCalls) {
                /* noCalls: a `new` parse — the '(' belongs to the
                 * construct, never to an invocation */
                /* keep the receiver under the callee (OP_GET_INDEX_KEEP)
                 * so the invoke protocol binds `this` — bracket-invoked
                 * methods bind their receiver, exactly like dot calls */
                emit(c, OP_GET_INDEX_KEEP, 0, 0);
                uint32_t spr = 0;
                uint32_t argc = parse_call_args(c, &spr);
                if (spr) emit(c, OP_INVOKE_SPREAD, argc, spr);
                else emit(c, OP_INVOKE, argc, 0);
                c->chainHasBase = 0;
                clear_ref_state(c);    /* a call is a value — never a reference */
            } else if ((after.type == TOK_PLUSPLUS ||
                        after.type == TOK_MINUSMINUS) && !after.nlb) {
                adv(c);
                emit(c, OP_INC_INDEX, after.type == TOK_MINUSMINUS ? 1 : 0, 0);
                clear_ref_state(c); /* assignment/update produces a value */
            } else if (after.type == TOK_ASSIGN) {
                if (c->optChainDepth > 0)
                    cerror(after.pos,
                           "SyntaxError: assignment through '?.' is not in "
                           "the Mikro profile (use an explicit null check)");
                adv(c);
                parse_assignment(c);
                emit(c, OP_SET_INDEX, 0, 0);
                clear_ref_state(c); /* assignment/update produces a value */
            } else if (compound_op(after.type)) {
                if (c->optChainDepth > 0)
                    cerror(after.pos,
                           "SyntaxError: assignment through '?.' is not in "
                           "the Mikro profile (use an explicit null check)");
                adv(c);
                emit(c, OP_GET_INDEX_KEEPKEY, 0, 0); /* [o, k', v] — ToPropertyKey once, after the base's unreadability check */
                parse_assignment(c);
                emit(c, compound_op(after.type), 0, 0);
                emit(c, OP_SET_INDEX, 0, 0);
                clear_ref_state(c); /* assignment/update produces a value */
            } else if (is_logical_assign(after.type)) {
                if (c->optChainDepth > 0)
                    cerror(after.pos,
                           "SyntaxError: assignment through '?.' is not in "
                           "the Mikro profile (use an explicit null check)");
                adv(c);
                emit(c, OP_GET_INDEX_KEEPKEY, 0, 0); /* [o, k', v] — ToPropertyKey once */
                /* [o, k', v] */
                emit(c, OP_DUP, 0, 0);
                uint32_t jB = logical_test(c, after.type);
                emit(c, OP_POP, 0, 0); /* [o, k] */
                parse_assignment(c);
                emit(c, OP_SET_INDEX, 0, 0);
                uint32_t jEndB = emit(c, OP_JMP, 0, 0);
                patch_jump(c, jB);
                emit(c, OP_POP_BELOW, 2, 0);
                patch_jump(c, jEndB);
                clear_ref_state(c); /* assignment/update produces a value */
            } else if (after.type == TOK_RPAREN && c->refParenDepth > 0) {
                /* a parenthesized reference — spill the receiver
                 * (mode 1: TOS-1, the key is TOS). Inside an optional
                 * chain the chain end disarms the spill for the
                 * nullish path (OP_CLEAR_REF pad) */
                emit(c, OP_SPILL_BASE, 1, 0);
                c->refPending = 1;
                if (c->optChainDepth > 0) c->optRefMaySpill = 1;
                emit(c, OP_GET_INDEX, 0, 0);
                c->chainHasBase = 0;
            } else {
                emit(c, OP_GET_INDEX, 0, 0);
                /* bracket-invoked calls lose `this` (documented slice
                 * boundary — deviation #10); the optional form matches */
                c->chainHasBase = 0;
            }
            continue;
        }

        if (t.type == TOK_LPAREN && !c->noCalls) {
            /* (noCalls: a `new` parse is consuming its callee; the first
             * '(' belongs to the construct, not to a call) */
            int optional = c->optChainNext; /* set by a pending '?.' arm */
            (void)optional; /* the '?.' arm sets chainHasBase itself; the */
                            /* invoke law reads chainHasBase alone */
            c->optChainNext = 0;
            uint32_t spr = 0;
            uint32_t argc = parse_call_args(c, &spr);
            if (c->refPushed) {
                /* a parenthesized callee kept its receiver — the
                 * stack holds [receiver, callee, args...] */
                c->refPushed--;
                if (spr) emit(c, OP_INVOKE_SPREAD, argc, spr);
                else emit(c, OP_INVOKE, argc, 0);
            } else if (c->chainHasBase) {
                /* a member callee — binds the receiver */
                if (spr) emit(c, OP_INVOKE_SPREAD, argc, spr);
                else emit(c, OP_INVOKE, argc, 0);
            } else if (spr) {
                emit(c, OP_CALL_SPREAD, argc, spr);
            } else {
                emit(c, OP_CALL, argc, 0);
            }
            c->chainHasBase = 0;
            clear_ref_state(c);        /* a call is a value — never a reference */
            c->lastReadKind = 0; /* call results aren't binding targets */
            continue;
        }

        break;
    }
    /* patch this chain's own '?.' end-jumps to the chain's end. If a
     * member read inside this chain spilled, the nullish short-circuit
     * path never ran the spill — it must land on an OP_CLEAR_REF pad
     * that disarms the pending reference; the fall-through (keep) path
     * jumps over the pad to keep its spill for the enclosing parens.
     * If a delete terminal fired inside this chain, the nullish path
     * never ran it — it must land on a pad that yields true (delete of
     * a non-reference yields true, spec) */
    if (c->optRefMaySpill || c->optDeleteMaySkip) {
        uint32_t endPc = c->unit->codeCount;
        uint32_t jCont = emit(c, OP_JMP, 0, 0);
        if (c->optRefMaySpill)
            emit(c, OP_CLEAR_REF, 0, 0);
        if (c->optDeleteMaySkip) {
            emit(c, OP_POP, 0, 0); /* the chain's undefined */
            emit(c, OP_CONST, pool_add(c, M_TRUE), 0);
        }
        for (uint32_t i = optBase; i < c->optEndCount; i++)
            c->unit->code[c->optEnd[i]].a = endPc + 1;
        c->unit->code[jCont].a = c->unit->codeCount;
    } else {
        for (uint32_t i = optBase; i < c->optEndCount; i++)
            c->unit->code[c->optEnd[i]].a = c->unit->codeCount;
    }
    c->optEndCount = optBase;
    c->optChainDepth = depthBase;
    c->chainHasBase = baseBase;
    c->optRefMaySpill = maySpillBase;
    c->optDeleteMaySkip = deleteBase;
    c->refPushed = refPushedBase; /* hand the enclosing chain its
                             pending parens hand-off back              */
}

static void parse_postfix(Compiler* c) {
    parse_primary(c);
    parse_postfix_loop(c);
}

/* ++x / --x on a binding carrier: emits the undeclared-read throw
 * trigger when needed, old+1/-1, and the store — the new value stays
 * on the stack, per prefix-update semantics. The Token owns id; freed
 * here. Shared by the bare-identifier and the cover `(x)` forms. */
static void emit_prefix_identifier(Compiler* c, Token id, int isDec) {
    Binding* b = find_binding(c, id.id);
    int up = -1;
    int dyn = 0;
    uint32_t dynName = 0;
    uint32_t clsNamePool = UINT32_MAX;
    if (!b) {
        int cq = const_through_chain(c, id.id);
        if (cq == 1)
            cerror(id.pos, "TypeError: Assignment to constant variable '%s'", id.id);
        if (cq == 2)
            clsNamePool = pool_add(c, m_ptr_value(m_string_new(
                id.id, (uint32_t)strlen(id.id))));
        up = resolve_upvalue(c, id.id);
        if (up < 0) {
            /* undeclared: the spec's runtime ReferenceError at the
             * execution point (the read already threw; the rest is
             * unreachable, kept shape-consistent) */
            dyn = 1; /* 0 is a valid pool idx — flag separately */
            dynName = pool_add(c, m_ptr_value(m_string_new(
                id.id, (uint32_t)strlen(id.id))));
        }
    } else if (b->isConst && b->isClassName) {
        clsNamePool = pool_add(c, m_ptr_value(m_string_new(
            id.id, (uint32_t)strlen(id.id))));
    } else if (b->isConst) {
        cerror(id.pos, "TypeError: Assignment to constant variable '%s'", id.id);
    }
    if (dyn) {
        emit(c, OP_GET_GLOBAL_DYNAMIC, dynName, 0);
        emit(c, OP_POP, 0, 0);
        emit(c, OP_GET_GLOBAL_DYNAMIC, dynName, 0);
    } else {
        emit(c, b ? OP_GET_LOCAL : OP_GET_UPVALUE, b ? b->slot : (uint32_t)up, 0);
    }
    /* ToNumber first (×1 forces it — ToNumber(symbol) throws, an object
     * operand walks the protocol; plain OP_ADD would concatenate strings) */
    emit(c, OP_CONST, pool_add(c, m_number_value(1.0)), 0);
    emit(c, OP_MUL, 0, 0);
    emit(c, OP_CONST, pool_add(c, m_number_value(1.0)), 0);
    emit(c, isDec ? OP_SUB : OP_ADD, 0, 0);
    if (dyn) emit(c, OP_SET_GLOBAL_DYNAMIC, dynName, 0);
    else if (clsNamePool != UINT32_MAX) emit(c, OP_CONST_ASSIGN_THROW, clsNamePool, 0);
    else emit(c, b ? OP_SET_LOCAL : OP_SET_UPVALUE, b ? b->slot : (uint32_t)up, 0);
    free(id.id);
}

/* the two "this read is a reference" signals, cleared together at every
 * value-forming emission:
 * refPending — a member read spilled its receiver (OP_SPILL_BASE) and
 * the enclosing ')' must decide (INSERT_REF / OP_DELETE_REF
 * / drop) or the enclosing parens decided already
 * lastReadKind— which kind of read produced the current value (0 = not
 * a reference / consumed; the strict `delete <bare ident>`
 * law reads it at the operand boundary)
 * Any construct that produces a value (arithmetic, bitwise, comparisons,
 * logical/nullish RHS+branches, comma, unary value operators, assignments,
 * updates, template interpolations, calls) severs the reference chain —
 * both signals must die there. Parenthesized expressions are transparent
 * only through nested parens (Node 26 / V8 law), and the parens arm
 * decides at its close. */
static void clear_ref_state(Compiler* c) {
    c->refPending = 0;
    c->lastReadKind = 0;
}

#define EXPR_DEPTH_MAX 512
static void parse_unary_inner(Compiler* c);
static void parse_unary(Compiler* c) {
    if (++c->exprDepth > EXPR_DEPTH_MAX)
        cerror(tok(c, 0).pos, "SyntaxError: expression nesting too deep "
                              "(profile bound)");
    parse_unary_inner(c);
    c->exprDepth--;
}
static void parse_unary_inner(Compiler* c) {
    Token t = tok(c, 0);

    if (str_is(t, "new")) {
        /* `new` binds tighter than calls: the callee parses with calls
         * suspended (its '(' becomes the construct's arg list), and the
         * constructed value keeps full postfix access in the re-entered
         * loop: `new C().m()`, `new C()[i]`, `new (f())(x)` all work. */
        adv(c);
        /* new.target — the meta-property is out of profile; loud, never
         * the vague "expected an expression" (the arrow-lexical shape
         * most tests exercise included) */
        if (tok(c, 0).type == TOK_DOT && str_is(tok(c, 1), "target"))
            cerror(t.pos, "SyntaxError: new.target is not in the Mikro profile");
        c->noCalls = 1;
        int savedDeleteNew = c->deleteMode;
        c->deleteMode = 0;
        parse_unary(c);
        c->deleteMode = savedDeleteNew;
        c->noCalls = 0;
        if (tok(c, 0).type == TOK_LPAREN) {
            uint32_t spr = 0;
            uint32_t argc = parse_call_args(c, &spr);
            if (spr)
                cerror(t.pos, "SyntaxError: construct with spread is not "
                              "in the Mikro profile");
            emit(c, OP_NEW, argc, 0);
        } else {
            emit(c, OP_NEW, 0, 0); /* `new C` — argless construct */
        }
        c->lastReadKind = 0;
        parse_postfix_loop(c); /* the constructed value continues the chain */
        return;
    }

    if (t.type == TOK_MINUS) {
        adv(c);
        int savedDelete = c->deleteMode;
        c->deleteMode = 0;
        parse_unary(c);
        c->deleteMode = savedDelete;
        clear_ref_state(c); /* unary consumes the operand — the spill is dead */
        emit(c, OP_NEG, 0, 0);
        return;
    }
    if (t.type == TOK_PLUS) { /* unary + is ToNumber (a no-op
                              * here was a silent-coercion bug — +("5"),
                              * +([]), +(null) must all answer numbers) */
        adv(c);
        int savedDelete = c->deleteMode;
        c->deleteMode = 0;
        parse_unary(c);
        c->deleteMode = savedDelete;
        clear_ref_state(c);
        emit(c, OP_TO_NUM, 0, 0);
        return;
    }
    if (t.type == TOK_BANG) {
        adv(c);
        int savedDelete = c->deleteMode;
        c->deleteMode = 0;
        parse_unary(c);
        c->deleteMode = savedDelete;
        clear_ref_state(c);
        emit(c, OP_NOT, 0, 0);
        return;
    }
    if (t.type == TOK_TILDE) {
        adv(c);
        int savedDelete = c->deleteMode;
        c->deleteMode = 0;
        parse_unary(c);
        c->deleteMode = savedDelete;
        clear_ref_state(c);
        emit(c, OP_BNOT, 0, 0);
        return;
    }
    if (t.type == TOK_ID && strcmp(t.id, "delete") == 0) {
        /* `delete <ref>` — the operand must reduce to a member
         * reference; the postfix chain loop emits OP_DELETE_* at the
         * terminal .name / [expr] step. `delete x` (bare identifier)
         * and `delete <non-member>` are strict-mode SyntaxErrors —
         * rejected here rather than miscompiled. */
        adv(c);
        int savedDelete = c->deleteMode;
        c->deleteMode = 1;
        parse_unary(c);
        if (c->deleteMode) {
            /* the terminal accessor arm did not consume it: the operand
             * is a value position. Strict truth splits two shapes — a
             * bare identifier is the early SyntaxError (unqualified
             * delete in strict mode); any other value (delete foo(),
             * delete +-~!0, delete true) evaluates its operand then
             * yields true, per spec */
            if (c->lastReadKind)
                cerror(t.pos, "SyntaxError: Delete of an unqualified "
                              "identifier in strict mode.");
            clear_ref_state(c); /* the operand is a value — the spill is dead */
            emit(c, OP_POP, 0, 0); /* the evaluated operand, discarded */
            emit(c, OP_CONST, pool_add(c, M_TRUE), 0);
        }
        c->deleteMode = savedDelete;
        return;
    }
    if (t.type == TOK_ID && strcmp(t.id, "void") == 0) {
        /* `void expr`: evaluate for side effects, result is always
         * undefined, per spec */
        adv(c);
        int savedDeleteVoid = c->deleteMode;
        c->deleteMode = 0; /* the operand is not a delete target */
        parse_unary(c);
        c->deleteMode = savedDeleteVoid;
        clear_ref_state(c);
        emit(c, OP_POP, 0, 0);
        emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
        return;
    }

    if (t.type == TOK_ID && strcmp(t.id, "await") == 0) {
        /* top-level await: es modules run their top level as an async
         * context (V8: `--input-type=module` accepts `await 1` at the
         * root); mikro's entry frame parks on it . An await
         * inside a parameter initializer is an early error everywhere
         * (the initializers evaluate in the caller's promise-less
         * context for async functions pre-ES2018, and node refuses the
         * shape for every async flavor) — refuse it at the parse */
        if (c->paramTdzFloor != 0xFFFFFFFFu)
            cerror(t.pos, "SyntaxError: Illegal await-expression in "
                          "formal parameters of async function");
        if (!c->isAsync && c->isFunction)
            cerror(t.pos, "SyntaxError: await is only legal inside async "
                          "functions");
        adv(c);
        int savedDeleteAwait = c->deleteMode;
        c->deleteMode = 0;
        parse_unary(c);
        c->deleteMode = savedDeleteAwait;
        emit(c, OP_AWAIT, 0, 0);
        c->sawAwait = 1; /*     needs to know (see the
                          * finally wrapper: it compiles async only when
                          * the finally body actually awaits) */
        c->lastReadKind = 0;
        return;
    }

    if (t.type == TOK_ID && strcmp(t.id, "yield") == 0) {
        /* yields are real in generator units (the frame suspends
         * through the OP_YIELD handshake); everywhere else they are a
         * loud SyntaxError — modules are strict, so node refuses the
         * identifier flavor too, never a silent undefined read */
        Token yTok = t;
        if (!c->isGenerator)
            cerror(yTok.pos,
                   "SyntaxError: yield outside a generator function");
        /* (an async generator's unit carries both annotations: isGenerator
         * accepts the yield; isAsync makes the awaits in the same body
         * ride the suspension — unifies them) */
        adv(c); /* 'yield' */
        int isStar = 0;
        if (tok(c, 0).type == TOK_STAR && !tok(c, 0).nlb) {
            isStar = 1;
            adv(c); /* 'yield*' */
        }
        Token nt = tok(c, 0);
        int hasOperand = !(nt.type == TOK_SEMI || nt.type == TOK_RBRACE ||
                           nt.type == TOK_COMMA || nt.type == TOK_RPAREN ||
                           nt.type == TOK_RBRACKET || nt.type == TOK_EOF ||
                           /* a colon (?:/: array holes/case) terminates a
                            * bare yield — the operand may not start with
                            * one (spec's lookahead law) */
                           nt.type == TOK_COLON ||
                           /* a template closes the substitution and resumes
                            * text — bare yield position there too */
                           nt.type == TOK_TPL_TEXT || nt.type == TOK_TPL_END ||
                           /* the [no LineTerminator here] binds only
                            * between yield and its operand/star — after a
                            * '*', the AssignmentExpression may begin on
                            * the next line (spec 15.5) */
                           (!isStar && nt.nlb));
        if (!hasOperand) {
            emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
        } else {
            /* the operand is a full AssignmentExpression per spec
             * (yield a = 5 binds a = 5 inside) */
            parse_assignment(c);
        }
        /* the op patches carry both pcs: a = the resume point after the
         * thunk (next(v) re-enters there with v pushed; the same pc the
         * delegate's terminal value lands at for yield*), b = the return-
         * completion thunk itself — the code right after the op runs
         * flushes the yield's lexically active finallys (the same
         * innermost-first sequence a literal `return v` emits) and
         * returns the pending value, so return() across try/finally
         * holds node's law. The thunk is entered only
         * by a return(v) resume */
        uint32_t opIdx = emit(c, isStar ? OP_YIELD_STAR : OP_YIELD, 0, 0);
        uint32_t thunkPc = (uint32_t)c->unit->codeCount;
        if (c->isAsync && c->isGenerator)
            emit(c, OP_AWAIT, 0, 0); /* AsyncGeneratorUnwrapYieldResumption:
                                        a return completion resumption is
                                        Await(v)ed before the finallys —
                                        the thenable's getter fires here
                                        ; a throw propagates as
                                        an abrupt completion in the body */
        emit_abrupt_unwind(c, UINT32_MAX); /* return across the yield:
                                              close every lexically
                                              active loop iterator and
                                              run the pending finallys,
                                              innermost-first — the same
                                              sequence a literal return
                                              emits */
        emit(c, OP_RETURN, 0, 0);
        patch_at(c, opIdx, (uint32_t)c->unit->codeCount); /* a: resume  */
        {
            Instr* yi = &c->unit->code[opIdx];
            yi->b = thunkPc;
        }
        return;
    }
    if (t.type == TOK_ID && strcmp(t.id, "typeof") == 0) {
        adv(c);
        /* typeof through parens is still reference-safe: `typeof (x)` /
         * `typeof ((x))` never throw on unresolvable names (spec's
         * IsUnresolvableReference exemption carries through grouping
         * that holds only the name). Probe the fully-parenthesized-id
         * shape; anything richer falls to the general unary path. */
        {
            Token z0 = tok(c, 0);
            if (z0.type == TOK_LPAREN) {
                Lexer lx = c->lx;
                lx.pos = z0.pos;
                int ok = 0;         /* probe verdict */
                uint32_t opens = 0; /* parens consumed before the name */
                for (;;) {
                    Token k = lex_next(&lx);
                    if (k.type == TOK_ERROR || k.type == TOK_EOF) {
                        if (k.id) free(k.id);
                        break;
                    }
                    if (k.type == TOK_LPAREN && opens < 16) {
                        opens++;
                        continue;
                    }
                    if (k.type == TOK_ID && !is_reserved(k.id) && opens > 0) {
                        uint32_t closers = 0;
                        for (;;) {
                            Token q = lex_next(&lx);
                            if (q.type == TOK_ERROR || q.type == TOK_EOF)
                                break;
                            if (q.type != TOK_RPAREN) break;
                            closers++;
                            if (closers == opens) { ok = 1; break; }
                        }
                        free(k.id);
                        break;
                    }
                    if (k.id) free(k.id);
                    break; /* ',': inner call, richer expr — general path */
                }
                if (ok) {
                    for (uint32_t pc = 0; pc < opens; pc++) adv(c); /* '(' */
                    Token inner = adv(c);
                    if (inner.type == TOK_ERROR) exit(1);
                    for (uint32_t pc = 0; pc < opens; pc++) adv(c); /* ')' */
                    if (c->inFieldInit && strcmp(inner.id, "arguments") == 0)
                        cerror(inner.pos,
                               "SyntaxError: 'arguments' is not allowed in "
                               "class field initializer or static "
                               "initialization block");
                    if (find_binding_in_scope(c, inner.id)) {
                        /* a shadowing local would double-declare via
                         * declare-binding — route through the read */
                        emit_identifier_read(c, inner.id, inner.pos);
                        free(inner.id);
                        clear_ref_state(c);
                        emit(c, OP_TYPEOF, 0, 0);
                        return;
                    }
                    Binding* b = find_binding(c, inner.id);
                    if (b) {
                        emit_binding_read(c, b, inner.id);
                        free(inner.id);
                        clear_ref_state(c);
                        emit(c, OP_TYPEOF, 0, 0);
                        return;
                    }
                    int up2 = resolve_upvalue(c, inner.id);
                    if (up2 >= 0) {
                        free(inner.id);
                        emit(c, OP_GET_UPVALUE, (uint32_t)up2, 0);
                        clear_ref_state(c);
                        emit(c, OP_TYPEOF, 0, 0);
                        return;
                    }
                    if (host_global_index(inner.id) >= 0) {
                        /* a compile-time global inside parens: read it
                         * and typeof it (the bare-name arm's route) —
                         * `typeof (Infinity)` was "undefined" before */
                        emit_identifier_read(c, inner.id, inner.pos);
                        free(inner.id);
                        clear_ref_state(c);
                        emit(c, OP_TYPEOF, 0, 0);
                        return;
                    }
                    /* unresolvable: typeof yields "undefined", no read */
                    free(inner.id);
                    emit(c, OP_CONST, pool_add(c, m_ptr_value(
                        m_string_new("undefined", 9))), 0);
                    return;
                }
            }
        }
        Token op = tok(c, 0);
        /* `typeof identifier` on a bare name never throws, per spec — all
         * bare-name cases are compiled directly; other shapes go through
         * the general unary path */
        if (op.type == TOK_ID && !is_read_reserved(op.id) &&
            tok(c, 1).type != TOK_DOT && tok(c, 1).type != TOK_LBRACKET &&
            tok(c, 1).type != TOK_LPAREN && tok(c, 1).type != TOK_OPTCHAIN &&
            /* a template next means the bare name is a tag — `typeof tag`x``
             * is typeof of a tagged template, never `(typeof tag)` + stray */
            tok(c, 1).type != TOK_TPL_TEXT && tok(c, 1).type != TOK_TPL_END &&
            host_global_index(op.id) < 0) {
            /* bare undeclared/global names excepted: typeof never throws,
             * but a global operand may be a call — `typeof Error("x")` —
             * so those fall to the general path below */
            if (c->inFieldInit && strcmp(op.id, "arguments") == 0)
                cerror(op.pos, "SyntaxError: 'arguments' is not allowed in "
                               "class field initializer or static "
                               "initialization block");
            Binding* b = find_binding(c, op.id);
            int up = -1;
            if (b) {
                adv(c);
                emit_binding_read(c, b, op.id);
            } else {
                up = resolve_upvalue(c, op.id);
                if (up >= 0) {
                    adv(c);
                    emit(c, OP_GET_UPVALUE, (uint32_t)up, 0);
                }
            }
            if (b || up >= 0) {
                free(op.id);
                clear_ref_state(c);
                emit(c, OP_TYPEOF, 0, 0);
                return;
            }
            adv(c); /* undeclared identifier: typeof yields "undefined" */
            free(op.id);
            emit(c, OP_CONST, pool_add(c, m_ptr_value(m_string_new("undefined", 9))), 0);
            return;
        }
        int savedDeleteTypeof = c->deleteMode;
        c->deleteMode = 0; /* the operand is not a delete target */
        parse_unary(c);
        c->deleteMode = savedDeleteTypeof;
        clear_ref_state(c);
        emit(c, OP_TYPEOF, 0, 0);
        return;
    }
    if (t.type == TOK_ID && strcmp(t.id, "void") == 0) {
        /* void UnaryExpression: evaluate the operand, discard it, yield
         * undefined (spec) — `void 0` and `typeof void 0` shapes.
         * (unreachable — the arm above matches first; kept in step) */
        adv(c);
        int savedDeleteVoid2 = c->deleteMode;
        c->deleteMode = 0;
        parse_unary(c);
        c->deleteMode = savedDeleteVoid2;
        emit(c, OP_POP, 0, 0);
        emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
        return;
    }
    if (t.type == TOK_PLUSPLUS || t.type == TOK_MINUSMINUS) {
        /* prefix updates: ++x / --x on identifiers (and the cover
         * form ++(x)), ++o.p / --o[k] and nested chains (++a.b.c)
         * through the prefixUpdate flag — the terminal accessor reads,
         * modifies, writes, and the new value is the expression value */
        adv(c);
        int isDec = (t.type == TOK_MINUSMINUS);
        Token n0 = tok(c, 0), n1 = tok(c, 1), n2 = tok(c, 2);
        if (n0.type == TOK_LPAREN && n1.type == TOK_ID &&
            !is_read_reserved(n1.id) && n2.type == TOK_RPAREN) {
            /* cover grammar: ++(x) — parens preserve the target */
            adv(c); /* ( */
            Token id = adv(c);
            adv(c); /* ) */
            emit_prefix_identifier(c, id, isDec);
            return;
        }
        if (n0.type == TOK_ID && !is_read_reserved(n0.id) &&
            (n1.type == TOK_DOT || n1.type == TOK_LBRACKET)) {
            /* member target: arm the flag; the chain's terminal
             * accessor arm intercepts and emits the prefix update;
             * call-shaped tails leave the flag live — loud below */
            c->prefixUpdate = isDec ? -1 : 1;
            parse_unary(c);
            if (c->prefixUpdate)
                cerror(tok(c, 0).pos,
                       "SyntaxError: '--/++' target is not updatable");
            return;
        }
        if (n0.type == TOK_ID && str_is(n0, "super") &&
            (n1.type == TOK_DOT || n1.type == TOK_LBRACKET)) {
            /* super member target: the super arm in parse_postfix_loop
             * owns the INCrement */
            c->prefixUpdate = isDec ? -1 : 1;
            parse_unary(c);
            if (c->prefixUpdate)
                cerror(tok(c, 0).pos,
                       "SyntaxError: '--/++' target is not updatable");
            return;
        }
        Token id = adv(c);
        if (id.type != TOK_ID)
            cerror(id.pos, "SyntaxError: '--/++' needs a binding operand (profile)");
        if (is_read_reserved(id.id))
            cerror(id.pos, "SyntaxError: invalid '--/++' target '%s'", id.id);
        emit_prefix_identifier(c, id, isDec);
        return;
    }
    parse_postfix(c);
}

/* exponentiation: right-associative, binds tighter than the multiplicative
 * level; a UnaryExpression may not stand directly before '**' (spec) */
static void parse_exponentiation(Compiler* c) {
    Token t = tok(c, 0);
    /* spec: the left operand of '**' is an UpdateExpression — prefix
     * ++/-- is legal (--base ** 2 === 9); only UnaryExpression operators
     * (- + ! ~ typeof void delete) may not stand directly before '**' */
    int unaryPrefix = t.type == TOK_MINUS || t.type == TOK_PLUS ||
                      t.type == TOK_BANG || t.type == TOK_TILDE ||
                      (t.type == TOK_ID && (str_is(t, "typeof") ||
                                            str_is(t, "void") ||
                                            str_is(t, "delete")));
    parse_unary(c);
    if (tok(c, 0).type == TOK_POW) {
        if (unaryPrefix)
            cerror(tok(c, 0).pos,
                   "SyntaxError: unary operator used immediately before "
                   "exponentiation expression; parenthesize to disambiguate");
        adv(c);
        parse_exponentiation(c); /* right-associative */
        emit(c, OP_POW, 0, 0);
        clear_ref_state(c);
    }
}

static void parse_term(Compiler* c) {
    parse_exponentiation(c);
    for (;;) {
        Token t = tok(c, 0);
        if (t.type == TOK_STAR || t.type == TOK_SLASH || t.type == TOK_PERCENT) {
            adv(c);
            parse_exponentiation(c);
            emit(c, t.type == TOK_STAR ? OP_MUL : t.type == TOK_SLASH ? OP_DIV : OP_MOD, 0, 0);
            clear_ref_state(c);
        } else {
            break;
        }
    }
}

static void parse_additive(Compiler* c) {
    parse_term(c);
    for (;;) {
        Token t = tok(c, 0);
        if (t.type == TOK_PLUS || t.type == TOK_MINUS) {
            adv(c);
            parse_term(c);
            emit(c, t.type == TOK_PLUS ? OP_ADD : OP_SUB, 0, 0);
            clear_ref_state(c);
        } else {
            break;
        }
    }
}

static void parse_shift(Compiler* c) {
    parse_additive(c);
    for (;;) {
        Token t = tok(c, 0);
        if (t.type == TOK_SHL || t.type == TOK_SHR || t.type == TOK_USHR) {
            adv(c);
            parse_additive(c);
            emit(c, t.type == TOK_SHL ? OP_SHL
                 : t.type == TOK_SHR ? OP_SHR : OP_USHR, 0, 0);
            clear_ref_state(c);
        } else {
            break;
        }
    }
}

static void parse_relational(Compiler* c) {
    /* `#x in obj` — the private-brand existence check. Only inside a
     * class (the name must be declared in an enclosing class), and the
     * operand is a ShiftExpression per the spec grammar. */
    if (tok(c, 0).type == TOK_PNAME) {
        Token pname = adv(c);
        const PrivDef* pd = find_priv(c, pname.id);
        if (!pd)
            cerror(pname.pos,
                   "SyntaxError: Private field '%s' must be declared in "
                   "an enclosing class", pname.id);
        if (!str_is(tok(c, 0), "in"))
            cerror(pname.pos,
                   "SyntaxError: unexpected private name '%s'", pname.id);
        adv(c); /* 'in' */
        uint32_t pid = pd->id;
        uint32_t who = pool_add(c,
            m_ptr_value(m_string_new(pname.id, (uint32_t)strlen(pname.id))));
        free(pname.id);
        parse_shift(c);
        emit(c, OP_PRIV_IN, pid, who);
        /* composition with further relational operators */
        for (;;) {
            Token t = tok(c, 0);
            if (t.type == TOK_LT || t.type == TOK_GT || t.type == TOK_LE ||
                t.type == TOK_GE) {
                uint8_t op = t.type == TOK_LT ? OP_LT
                           : t.type == TOK_GT ? OP_GT
                           : t.type == TOK_LE ? OP_LE
                                                : OP_GE;
                adv(c);
                parse_shift(c);
                emit(c, op, 0, 0);
                clear_ref_state(c);
                continue;
            }
            if (str_is(t, "instanceof")) {
                adv(c);
                parse_unary(c);
                emit(c, OP_INSTANCEOF, 0, 0);
                clear_ref_state(c);
                continue;
            }
            if (str_is(t, "in")) {
                adv(c);
                parse_unary(c);
                emit(c, OP_IN, 0, 0);
                clear_ref_state(c);
                continue;
            }
            break;
        }
        return;
    }
    parse_shift(c);
    for (;;) {
        Token t = tok(c, 0);
        if (t.type == TOK_LT || t.type == TOK_GT || t.type == TOK_LE || t.type == TOK_GE) {
            uint8_t op = t.type == TOK_LT   ? OP_LT
                         : t.type == TOK_GT ? OP_GT
                         : t.type == TOK_LE ? OP_LE
                                            : OP_GE;
            adv(c);
            parse_shift(c);
            emit(c, op, 0, 0);
            clear_ref_state(c);
        } else if (str_is(t, "instanceof")) {
            /* left-associative, relational precedence, per spec */
            adv(c);
            parse_unary(c);
            emit(c, OP_INSTANCEOF, 0, 0);
            clear_ref_state(c);
        } else if (str_is(t, "in")) {
            /* reached only outside a for-in head, so this is
             * unambiguously the relational binary operator */
            adv(c);
            parse_unary(c);
            emit(c, OP_IN, 0, 0);
            clear_ref_state(c);
        } else {
            break;
        }
    }
}

static void parse_equality(Compiler* c) {
    parse_relational(c);
    for (;;) {
        Token t = tok(c, 0);
        if (t.type == TOK_EQEQ || t.type == TOK_EQEQEQ || t.type == TOK_BANGEQ ||
            t.type == TOK_BANGEQEQ) {
            adv(c);
            parse_relational(c);
            if (t.type == TOK_EQEQ || t.type == TOK_BANGEQ)
                emit(c, OP_LOOSE_EQ, 0, 0);
            else
                emit(c, OP_STRICT_EQ, 0, 0);
            if (t.type == TOK_BANGEQ || t.type == TOK_BANGEQEQ) emit(c, OP_NOT, 0, 0);
            clear_ref_state(c);
        } else {
            break;
        }
    }
}

/* bitwise & | ^ — spec precedence: tighter than && and ||, looser than
 * equality. `a & b` yields ToInt32(a) & ToInt32(b) per the usual spec
 * conversions (see the VM ops). */
static void parse_bitand(Compiler* c) {
    parse_equality(c);
    while (tok(c, 0).type == TOK_AMP) {
        adv(c);
        parse_equality(c);
        emit(c, OP_BAND, 0, 0);
        clear_ref_state(c);
    }
}

static void parse_bitxor(Compiler* c) {
    parse_bitand(c);
    while (tok(c, 0).type == TOK_CARET) {
        adv(c);
        parse_bitand(c);
        emit(c, OP_BXOR, 0, 0);
        clear_ref_state(c);
    }
}

static void parse_bitor(Compiler* c) {
    parse_bitxor(c);
    while (tok(c, 0).type == TOK_PIPE) {
        adv(c);
        parse_bitxor(c);
        emit(c, OP_BOR, 0, 0);
        clear_ref_state(c);
    }
}

/* && and || are value-preserving per spec: `a && b` yields a if falsy, b
 * otherwise. dup + branch keeps the left value on the stack either way.
 * The trailing nullish check enforces the spec's no-mixing rule. */
static void parse_logical_and(Compiler* c) {
    if (c->inNullishRhs && tok(c, 0).type == TOK_ANDAND)
        cerror(tok(c, 0).pos, "SyntaxError: mixing ?? with && or || "
                              "requires parentheses");
    parse_bitor(c);
    while (tok(c, 0).type == TOK_ANDAND) {
        if (c->inNullishRhs)
            cerror(tok(c, 0).pos, "SyntaxError: mixing ?? with && or || "
                                  "requires parentheses");
        adv(c);
        emit(c, OP_DUP, 0, 0);
        uint32_t j = emit(c, OP_JMP_IF_FALSE, 0, 0);
        emit(c, OP_POP, 0, 0);
        parse_bitor(c);
        clear_ref_state(c); /* the && operand is a value — not a reference */
        patch_jump(c, j);
        if (tok(c, 0).type == TOK_NULLISH)
            cerror(tok(c, 0).pos, "SyntaxError: mixing ?? with && or || "
                                  "requires parentheses");
    }
}

static void parse_logical_or(Compiler* c) {
    if (c->inNullishRhs && tok(c, 0).type == TOK_OROR)
        cerror(tok(c, 0).pos, "SyntaxError: mixing ?? with && or || "
                              "requires parentheses");
    parse_logical_and(c);
    while (tok(c, 0).type == TOK_OROR) {
        if (c->inNullishRhs)
            cerror(tok(c, 0).pos, "SyntaxError: mixing ?? with && or || "
                                  "requires parentheses");
        adv(c);
        emit(c, OP_DUP, 0, 0);
        uint32_t j = emit(c, OP_JMP_IF_TRUE, 0, 0);
        emit(c, OP_POP, 0, 0);
        parse_logical_and(c);
        clear_ref_state(c);
        patch_jump(c, j);
        if (tok(c, 0).type == TOK_NULLISH)
            cerror(tok(c, 0).pos, "SyntaxError: mixing ?? with && or || "
                                  "requires parentheses");
    }
}

void parse_assignment(Compiler* c) {
    /* single-param arrow: `x => ...` — checked before assignments */
    Token a0 = tok(c, 0);
    Token a1 = tok(c, 1);

    if (a0.type == TOK_ID && a1.type == TOK_ARROW) {
        if (is_reserved(a0.id))
            cerror(a0.pos, "SyntaxError: invalid arrow parameter '%s'", a0.id);
        uint32_t fnIdx = compile_expr_function(c, a0.pos, FK_ARROW1, "", 0,0, a0.pos);
        emit(c, OP_CLOSURE, fnIdx, c->prog->functions[fnIdx].nUp);
        return;
    }

    /* async arrows: `async x => …` / `async (x) => …` */
    if (a0.type == TOK_ID && !a0.esc && !a1.nlb &&
        strcmp(a0.id, "async") == 0 &&
        a1.type == TOK_ID && !is_reserved(a1.id) && tok(c, 2).type == TOK_ARROW) {
        uint32_t fnIdx = compile_expr_function(c, a1.pos, FK_ARROW1, "", 1,0, a0.pos);
        emit(c, OP_CLOSURE, fnIdx, c->prog->functions[fnIdx].nUp);
        return;
    }
    if (a0.type == TOK_ID && !a0.esc && !a1.nlb &&
        a1.type == TOK_LPAREN && arrow_probe(c, a1.pos)) {
        uint32_t fnIdx = compile_expr_function(c, a1.pos, FK_ARROW, "", 1,0, a0.pos);
        emit(c, OP_CLOSURE, fnIdx, c->prog->functions[fnIdx].nUp);
        return;
    }

    /* cover grammar: `(x) = v` / `(x) op= v` — a grouping of a bare
     * identifier preserves IsValidSimpleAssignmentTarget (spec); the
     * statement arm below cannot see through the parens */
    if (a0.type == TOK_LPAREN &&
        tok(c, 1).type == TOK_ID && !is_reserved(tok(c, 1).id) &&
        tok(c, 2).type == TOK_RPAREN &&
        (tok(c, 3).type == TOK_ASSIGN || compound_op(tok(c, 3).type) ||
         is_logical_assign(tok(c, 3).type))) {
        adv(c); /* ( */
        Token id = adv(c);
        Token rp = adv(c); /* ) */
        if (rp.type == TOK_ERROR) exit(1);
        Binding* b = find_binding(c, id.id);
        int up = -1;
        int dyn = 0;
        uint32_t dynName = 0;
        uint32_t clsNamePool = UINT32_MAX;
        if (!b) {
            int cq = const_through_chain(c, id.id);
            if (cq == 1)
                /* law: an outer-scope const reached through the
                 * chain refuses at compile time, same as a local one */
                cerror(id.pos, "TypeError: Assignment to constant variable '%s'", id.id);
            if (cq == 2)
                clsNamePool = pool_add(c, m_ptr_value(m_string_new(
                    id.id, (uint32_t)strlen(id.id))));
            up = resolve_upvalue(c, id.id);
            if (up < 0) {
                dyn = 1; /* 0 is a valid pool idx — flag separately */
                dynName = pool_add(c, m_ptr_value(m_string_new(
                    id.id, (uint32_t)strlen(id.id))));
                if (tok(c, 0).type != TOK_ASSIGN)
                    emit(c, OP_GET_GLOBAL_DYNAMIC, dynName, 0);
            }
        } else if (b->isConst && b->isClassName) {
            clsNamePool = pool_add(c, m_ptr_value(m_string_new(
                id.id, (uint32_t)strlen(id.id))));
        } else if (b->isConst) {
            cerror(id.pos, "TypeError: Assignment to constant variable '%s'", id.id);
        }
        Token op = adv(c);
        if (op.type == TOK_ASSIGN) {
            size_t initPos = tok(c, 0).pos;
            (void)initPos;
            parse_assignment(c);
            /* spec NamedEvaluation does not fire for a parenthesized
             * target — `(x) = function () {}` leaves the name "" (node
             * probe-verified); the parens break IsIdentifierRef */
            free(id.id);
        } else if (is_logical_assign(op.type)) {
            if (b) emit_binding_read(c, b, id.id);
            else if (up >= 0) emit(c, OP_GET_UPVALUE, (uint32_t)up, 0);
            /* else: dyn — OP_GET_GLOBAL_DYNAMIC already emitted at
             * binding time (the non-`=` law) */
            free(id.id);
            /* [x] — short-circuit leaves [x] untouched */
            emit(c, OP_DUP, 0, 0);
            uint32_t jPa = logical_test(c, op.type);
            emit(c, OP_POP, 0, 0);
            parse_assignment(c);
            if (dyn) emit(c, OP_SET_GLOBAL_DYNAMIC, dynName, 0);
            else if (clsNamePool != UINT32_MAX) emit(c, OP_CONST_ASSIGN_THROW, clsNamePool, 0);
            else emit(c, b ? OP_SET_LOCAL : OP_SET_UPVALUE,
                      b ? b->slot : (uint32_t)up, 0);
            uint32_t jEndPa = emit(c, OP_JMP, 0, 0);
            patch_jump(c, jPa);
            patch_jump(c, jEndPa);
            return;
        } else {
            if (b) emit_binding_read(c, b, id.id);
            else if (up >= 0) emit(c, OP_GET_UPVALUE, (uint32_t)up, 0);
            free(id.id);
            parse_assignment(c);
            emit(c, compound_op(op.type), 0, 0);
        }
        if (dyn) emit(c, OP_SET_GLOBAL_DYNAMIC, dynName, 0);
        else if (clsNamePool != UINT32_MAX) emit(c, OP_CONST_ASSIGN_THROW, clsNamePool, 0);
        else emit(c, b ? OP_SET_LOCAL : OP_SET_UPVALUE,
                  b ? b->slot : (uint32_t)up, 0);
        return;
    }

    /* assignment level: `id op= ...` — the compound_op table is the
     * single source of truth for the arithmetic/bitwise/pow operators */
    if (a0.type == TOK_ID && (a1.type == TOK_ASSIGN || compound_op(a1.type) || is_logical_assign(a1.type))) {
        if (is_reserved(a0.id))
            cerror(a0.pos, "Invalid assignment target '%s'", a0.id);
        Binding* b = find_binding(c, a0.id);
        int up = -1;
        int dyn = 0;               /* undeclared target: runtime throw */
        uint32_t dynName = 0;
        uint32_t clsNamePool = UINT32_MAX;
        if (!b) {
            int cq = const_through_chain(c, a0.id);
            if (cq == 1)
                /* law: an outer-scope const reached through the
                 * chain refuses at compile time, same as a local one */
                cerror(a0.pos, "TypeError: Assignment to constant variable '%s'", a0.id);
            if (cq == 2)
                clsNamePool = pool_add(c, m_ptr_value(m_string_new(
                    a0.id, (uint32_t)strlen(a0.id))));
            up = resolve_upvalue(c, a0.id);
            if (up < 0) {
                /* strict assignment to an undeclared name: a ReferenceError
                 * at the execution point. Compound reads throw before the
                 * rhs evaluates (GetValue of the reference); plain `=` sets
                 * after it (PutValue), per spec evaluation order. */
                dyn = 1; /* NOTE: 0 is a valid pool idx — flag separately */
                dynName = pool_add(c, m_ptr_value(m_string_new(
                    a0.id, (uint32_t)strlen(a0.id))));
                if (a1.type != TOK_ASSIGN)
                    emit(c, OP_GET_GLOBAL_DYNAMIC, dynName, 0);
            }
        } else if (b->isConst && b->isClassName) {
            clsNamePool = pool_add(c, m_ptr_value(m_string_new(
                a0.id, (uint32_t)strlen(a0.id))));
        } else if (b->isConst) {
            cerror(a0.pos, "TypeError: Assignment to constant variable '%s'", a0.id);
        }

        adv(c); /* id */
        Token op = adv(c);

        if (op.type == TOK_ASSIGN) {
            size_t initPos = tok(c, 0).pos;
            if (tok(c, 0).type == TOK_ID && str_is(tok(c, 0), "class"))
                c->classNameHint = xstrdup(a0.id);
            parse_assignment(c);
            if (c->classNameHint) { free(c->classNameHint); c->classNameHint = NULL; }
            emit_infer_fn_name_top(c, initPos, a0.id, UINT32_MAX);
        } else if (is_logical_assign(op.type)) {
            size_t initPos = tok(c, 0).pos;
            if (b) emit_binding_read(c, b, a0.id);
            else if (up >= 0) emit(c, OP_GET_UPVALUE, (uint32_t)up, 0);
            /* else: dyn — OP_GET_GLOBAL_DYNAMIC emitted at binding time */
            /* [x] — short-circuit leaves [x] untouched */
            emit(c, OP_DUP, 0, 0);
            uint32_t jL = logical_test(c, op.type);
            emit(c, OP_POP, 0, 0);
            parse_assignment(c);
            /* NamedEvaluation: an anonymous function definition RHS
             * bound to an IdentifierRef mints the target's name as its
             * .name (only the assign arm runs the RHS — the
             * short-circuit path mints nothing) */
            emit_infer_fn_name_top(c, initPos, a0.id, UINT32_MAX);
            if (dyn) emit(c, OP_SET_GLOBAL_DYNAMIC, dynName, 0);
            else if (clsNamePool != UINT32_MAX) emit(c, OP_CONST_ASSIGN_THROW, clsNamePool, 0);
            else emit(c, b ? OP_SET_LOCAL : OP_SET_UPVALUE, b ? b->slot : (uint32_t)up, 0);
            uint32_t jEndL = emit(c, OP_JMP, 0, 0);
            patch_jump(c, jL);
            patch_jump(c, jEndL);
            return;
        } else {
            if (b) emit_binding_read(c, b, a0.id);
            else if (up >= 0) emit(c, OP_GET_UPVALUE, (uint32_t)up, 0);
            parse_assignment(c);
            emit(c, compound_op(op.type), 0, 0);
        }
        /* the compound read of an undeclared name never gets here (it
         * threw); plain `=` sets after the rhs — the store fails here */
        if (dyn) emit(c, OP_SET_GLOBAL_DYNAMIC, dynName, 0);
        else if (clsNamePool != UINT32_MAX) emit(c, OP_CONST_ASSIGN_THROW, clsNamePool, 0);
        else emit(c, b ? OP_SET_LOCAL : OP_SET_UPVALUE, b ? b->slot : (uint32_t)up, 0);
        return;
    }

    /* nullish coalescing: parsed after || but cannot mix with it */
    parse_logical_or(c);
    while (tok(c, 0).type == TOK_NULLISH) {
        adv(c);
        emit(c, OP_DUP, 0, 0);
        emit(c, OP_IS_NULLISH, 0, 0);     /* pops the dup */
        uint32_t j = emit(c, OP_JMP_IF_FALSE, 0, 0);
        emit(c, OP_POP, 0, 0);            /* drop the receiver copy */
        c->inNullishRhs = 1;
        parse_logical_or(c);              /* RHS */
        c->inNullishRhs = 0;
        clear_ref_state(c);
        patch_jump(c, j);
    }
    if (tok(c, 0).type == TOK_QUESTION) {
        adv(c); /* consume '?' — the condition is on the stack */
        uint32_t jFalse = emit(c, OP_JMP_IF_FALSE, 0, 0);
        parse_assignment(c); /* true branch (assignment level, per spec) */
        clear_ref_state(c);
        Token colon = adv(c);
        if (colon.type != TOK_COLON) cerror(colon.pos, "expected ':' in ternary");
        uint32_t jEnd = emit(c, OP_JMP, 0, 0);
        patch_jump(c, jFalse); /* false branch starts here */
        parse_assignment(c); /* false branch */
        clear_ref_state(c);
        patch_jump(c, jEnd);
    }
}

/* the comma/sequence operator: lowest precedence, left-associative;
 * every operand but the last evaluates for side effects and is dropped */
static void parse_expression(Compiler* c) {
    parse_assignment(c);
    while (tok(c, 0).type == TOK_COMMA) {
        adv(c);
        emit(c, OP_POP, 0, 0);
        /* the comma discards a value — the spill from the discarded
         * operand is dead (the sequence is never a reference) */
        clear_ref_state(c);
        parse_assignment(c);
        clear_ref_state(c);
    }
}

/* — statements — */

static void parse_body(Compiler* c) {
    Token t = tok(c, 0);
    if (t.type == TOK_LBRACE) {
        parse_statement(c);
        return;
    }
    if (t.type == TOK_ID && t.id && (is_decl_keyword(t.id) || strcmp(t.id, "function") == 0))
        cerror(t.pos, "SyntaxError: declaration requires braces in single-statement body");
    parse_statement(c);
}


/* — try/catch/finally/throw — */

/* lookahead: does a finally clause follow the try (and optional catch)?
 * The lexer copy re-lexes deterministically from its position, exactly the
 * scan_region pattern. */
static int try_has_finally(Lexer* copy) {
    Token t = lex_next(copy);
    if (t.type != TOK_LBRACE) { if (t.id) free(t.id); return 0; }
    int depth = 1;
    while (depth > 0) {
        Token k = lex_next(copy);
        if (k.type == TOK_ERROR || k.type == TOK_EOF) return 0;
        if (k.id) free(k.id);
        if (k.type == TOK_LBRACE) depth++; else if (k.type == TOK_RBRACE) depth--;
    }
    t = lex_next(copy);
    if (t.type == TOK_ID && t.id && strcmp(t.id, "catch") == 0) {
        free(t.id);
        t = lex_next(copy);
        if (t.type == TOK_LPAREN) {
            int pd = 1;
            while (pd > 0) {
                Token k = lex_next(copy);
                if (k.type == TOK_ERROR || k.type == TOK_EOF) return 0;
                if (k.id) free(k.id);
                if (k.type == TOK_LPAREN) pd++; else if (k.type == TOK_RPAREN) pd--;
            }
            t = lex_next(copy);
        }
        if (t.type != TOK_LBRACE) return 0;
        depth = 1;
        while (depth > 0) {
            Token k = lex_next(copy);
            if (k.type == TOK_ERROR || k.type == TOK_EOF) return 0;
            if (k.id) free(k.id);
            if (k.type == TOK_LBRACE) depth++; else if (k.type == TOK_RBRACE) depth--;
        }
        t = lex_next(copy);
    }
    int found = (t.type == TOK_ID && t.id && strcmp(t.id, "finally") == 0);
    if (t.id) free(t.id);
    return found;
}

void patch_at(Compiler* c, uint32_t idx, uint32_t target) {
    c->unit->code[idx].a = target;
}

/* compile the finally block as a hidden closure named '<finally>'. The
 * child takes the parent's stream position at the finally block and
 * returns it after the closing brace — same hand-back as arrows. */
static void compile_finally_unit(Compiler* parent, uint32_t fnIdx) {
    size_t start = tok(parent, 0).pos;
    adv(parent); /* 'finally' */
    Token lb = adv(parent);
    if (lb.type != TOK_LBRACE) cerror(lb.pos, "Expected '{' to open finally block");

    parent->prog->functions[fnIdx].isArrow = 0;
    parent->prog->functions[fnIdx].nparams = 0;
    /* the finally trampoline runs the finally block — it
     * inherits the enclosing unit's home like an arrow would (the
     * block is lexically the unit's code) */
    parent->prog->functions[fnIdx].homeKind = 4;

    MLexMode finallyMode;
    m_lex_mode_save(&finallyMode, &parent->lx);

    Compiler f = {0}; f.restSlot = 0xFFFFFFFFu; f.selfSlot = 0xFFFFFFFFu; f.paramTdzFloor = 0xFFFFFFFFu;
    f.firstDefault = 0xFFFFFFFFu;
    f.privTable = parent->privTable;   /* class-private names see the body */
    f.prog = parent->prog;
    f.enclosing = parent;
    f.isFunction = 1;
    f.homeInstSlot = -1;
    f.homeClsSlot = -1;
    f.homeCtx = 0;
    f.superBase = 0;
    f.superHome = parent->superHome;
    f.isAsync = parent->isAsync; /* awaits inside a finally in an async body */
    f.isGenerator = parent->isGenerator; /* a yield inside the finally
         * suspension-ranges the whole drive : the wrapper's frame
         * rides above the floor; gen_capture spans [floor, fcount) */
    f.defIdx = fnIdx;
    f.inFinallyWrapper = 1;
    f.unit = calloc(1, sizeof(Program));
    if (!f.unit) m_fatal("out of memory");
    lex_init(&f.lx, parent->lx.src, parent->lx.len);
    f.lx.pos = start;

    /* consume 'finally' + '{' in the child's own view (identical bytes) */
    Token fw = adv(&f);
    if (fw.type != TOK_ID || strcmp(fw.id, "finally") != 0)
        cerror(fw.pos, "internal: finally desync");
    free(fw.id);
    Token flb = adv(&f);
    if (flb.type != TOK_LBRACE) cerror(flb.pos, "internal: finally desync on '{'");

    RegionScan rs = {0};
    Lexer scanLx = f.lx;
    scan_region(&scanLx, 1, &rs);
    if (rs.err) exit(1);
    enter_region(&f, &rs);
    free(rs.fns);
    free(rs.lets);

    while (tok(&f, 0).type != TOK_RBRACE && tok(&f, 0).type != TOK_EOF)
        parse_statement(&f);
    Token rb = adv(&f);
    if (rb.type != TOK_RBRACE) cerror(rb.pos, "expected '}' to close finally block");

    emit(&f, OP_CONST, pool_add(&f, M_UNDEFINED), 0);
    emit(&f, OP_RETURN, 0, 0);

    parent->prog->functions[fnIdx].code = f.unit;
    /* awaiting inside a finally is spec-legal in an
     * enclosing async function, and the wrapper owns the await's
     * suspension — so it must be a real async function (its own
     * promise) whenever its body actually awaits. Sync finallys stay
     * plain zero-promise calls: the enclosing dispatch awaits the
     * wrapper's result, and a non-async wrapper returns undefined,
     * which OP_AWAIT passes straight through — the sync-era behavior
     * for every finally that does not await. */
    parent->prog->functions[fnIdx].isAsync = f.sawAwait;

    /* patch deferred OP_CLOSURE upvalue counts (see Compiler note) */
    uint32_t nUp = parent->prog->functions[fnIdx].nUp;
    for (uint32_t i = 0; i < parent->nUpvaluePatches; i++) {
        if (parent->upvaluePatchFns[i] == fnIdx)
            parent->unit->code[parent->upvaluePatchAt[i]].b = nUp;
    }

    /* hand the child's position + lookahead back to the parent */
    parent->lx = f.lx;
    m_lex_mode_restore(&parent->lx, &finallyMode);
    for (int i = 0; i < f.tcount; i++) parent->buf[i] = f.buf[i];
    parent->tcount = f.tcount;
}

static void parse_try(Compiler* c) {
    Token kw = adv(c); /* 'try' */
    free(kw.id);
    /* the raw lexer sits exactly at the try body's '{' here — capture it
     * before any tok() prefetch so the finally pre-scan can re-lex it */
    size_t tryBodyPos = c->lx.pos;
    if (tok(c, 0).type != TOK_LBRACE)
        cerror(kw.pos, "Expected '{' after 'try'");

    /* does a finally clause follow? if so, reserve its wrapper slot now —
     * flush sites inside try/catch bodies emit OP_CLOSURE finIdx. The raw
     * lexer sits exactly at the try body's '{' right here (nothing between
     * adv('try') and this point lexes ahead), so a copy of it re-lexes
     * deterministically. */
    int hasFinally = 0;
    uint32_t finIdx = 0;
    {
        Lexer copy;
        lex_init(&copy, c->lx.src, c->lx.len);
        copy.pos = tryBodyPos; /* exactly at the try body's '{' */
        hasFinally = try_has_finally(&copy);
    }
    if (hasFinally) {
        if (c->finallyCount >= 16)
            m_fatal("finally nesting too deep (profile bound)");
        finIdx = register_fndef(c, "<finally>");
        c->finallySeq[c->finallyCount] = c->seqCounter++;
        c->finallyFns[c->finallyCount++] = finIdx;
    }

    int pushHndl = (int)emit(c, OP_PUSH_HANDLER, 0, 0); /* a patched to hA */

    /* the try body is an ordinary block */
    parse_block(c);

    emit(c, OP_POP_HANDLER, 0, 0);
    if (hasFinally) emit_finally_call(c, finIdx);

    /* normal path skips the catch/relay code — always, when any follows */
    uint32_t endJumps[2];
    int nEnd = 0;
    endJumps[nEnd++] = emit(c, OP_JMP, 0, 0); /* patched at 'end' */

    int hasCatch = 0;
    if (str_is(tok(c, 0), "catch"))
        hasCatch = 1;

    /* hA: delivery lands here. If no catch exists, this is the finally
     * relay (run finally, then rethrow) directly below */
    uint32_t catchPc = c->unit->codeCount;
    patch_at(c, (uint32_t)pushHndl, catchPc);

    if (hasCatch) {
        adv(c); /* 'catch' */

        begin_scope(c); /* covers the param + body lets */
        uint32_t pushCatchHndl = 0;
        int hasCatchHndl = 0;
        if (hasFinally) {
            pushCatchHndl = emit(c, OP_PUSH_HANDLER, 0, 0); /* patched to hB */
            hasCatchHndl = 1;
        }

        /* optional catch parameter (ES2019): the delivery pushed the
         * exception value at exactly this slot. Any BindingPattern is
         * legal here (BindingIdentifier | ObjectBindingPattern |
         * ArrayBindingPattern) — the value slot and the leaf locals
         * follow the same emit_pattern law as a destructuring
         * declarator */
        Token lp = adv(c);
        if (lp.type == TOK_LPAREN) {
            Token p = adv(c);
            if (p.type == TOK_LBRACE || p.type == TOK_LBRACKET) {
                struct PNode* pat =
                    parse_pattern_build(c, p.type == TOK_LBRACE, 0);
                Token rp = adv(c);
                if (rp.type != TOK_RPAREN)
                    cerror(rp.pos, "Expected ')' after catch parameter");
                emit_pattern(c, pat, 0, 0);
                pnode_free(pat);
            } else if (p.type == TOK_ID) {
                if (is_reserved(p.id))
                    cerror(p.pos, "SyntaxError: '%s' is reserved", p.id);
                declare_binding(c, p.pos, p.id, 0, 0);
                Token rp = adv(c);
                if (rp.type != TOK_RPAREN)
                    cerror(rp.pos, "Expected ')' after catch parameter");
            } else {
                cerror(p.pos, "Expected catch parameter");
            }
            Token lb = adv(c);
            if (lb.type != TOK_LBRACE)
                cerror(lb.pos, "Expected '{' to open catch block");
        } else if (lp.type == TOK_LBRACE) {
            emit(c, OP_POP, 0, 0); /* swallow the exception value */
        } else {
            cerror(lp.pos, "Expected '(' or '{' after catch");
        }

        RegionScan rs = {0};
        Lexer scanLx = c->lx;
        scan_region(&scanLx, 1, &rs);
        if (rs.err) exit(1);
        region_drop_vars(&rs);
        enter_region(c, &rs);
        free(rs.fns);
        free(rs.lets);

        while (tok(c, 0).type != TOK_RBRACE && tok(c, 0).type != TOK_EOF)
            parse_statement(c);
        Token rb = adv(c);
        if (rb.type != TOK_RBRACE)
            cerror(rb.pos, "expected '}' to close catch block");
        emit(c, OP_CLOSE_SLOTS, c->scope->entry, 0);
        if (hasCatchHndl) emit(c, OP_POP_HANDLER, 0, 0);
        if (hasFinally) emit_finally_call(c, finIdx);
        /* the catch path must pass through the POP_N (the delivered
         * exception rode in the param slot); the normal path jumps
         * clear of it, so it stays inline here, before the jump. */
        end_scope(c);
        endJumps[nEnd++] = emit(c, OP_JMP, 0, 0);

        if (hasCatchHndl) {
            /* hB: catch body threw — run finally, then rethrow */
            uint32_t hBPc = c->unit->codeCount;
            patch_at(c, pushCatchHndl, hBPc);
            emit_finally_call(c, finIdx);
            emit(c, OP_THROW, 0, 0);
        }
    } else if (hasFinally) {
        /* hA is the relay: the exception rides on the stack */
        emit_finally_call(c, finIdx);
        emit(c, OP_THROW, 0, 0);
    } else {
        cerror(kw.pos, "SyntaxError: try requires a catch or finally clause");
    }

    if (hasFinally) c->finallyCount--;

    /* compile the finally block into the reserved slot, consuming it from
     * the stream (if the parent sits on it right now) */
    if (hasFinally) {
        if (!str_is(tok(c, 0), "finally"))
            cerror(tok(c, 0).pos, "Internal: finally clause missing after try/catch");
        compile_finally_unit(c, finIdx);
    }

    uint32_t endPc = c->unit->codeCount;
    for (int i = 0; i < nEnd; i++) patch_at(c, endJumps[i], endPc);
}

/* spec ASI: a statement's ';' may be omitted only where a line
 * terminator precedes the next token, or that token closes the block
 * ('}' / EOF). Enforced at every statement terminator so a
 * same-line stream can never quietly split into two statements
 * (`const u = t.5`, `a=1 b=2`). */
static void stmt_semi(Compiler* c) {
    Token t = tok(c, 0);
    if (t.type == TOK_SEMI) { adv(c); return; }
    if (t.type == TOK_RBRACE || t.type == TOK_EOF || t.nlb) return;
    cerror(t.pos, "SyntaxError: expected ';' — a statement ends at ';' "
                  "or a line break (ASI)");
}

static void parse_throw(Compiler* c) {
    Token kw = adv(c); /* 'throw' */
    free(kw.id);
    /* restricted production: no ASI between throw and its operand */
    if (tok(c, 0).nlb)
        cerror(kw.pos, "SyntaxError: illegal newline after 'throw' "
                       "(the operand starts on the same line)");
    parse_expression(c);
    stmt_semi(c);
    /* no site flush: the delivery chains through each enclosing finally
     * relay in order, innermost wrapper first — spec order */
    emit(c, OP_THROW, 0, 0);
}

/* spec: `var` hoists through blocks to the function scope — the
 * function-level region scan already recorded and declared it (the
 * any-depth recording); a mini-region (block, catch, switch clause)
 * drops its var records so its now-scope holds only let/const, and
 * no block-shadow eats the assignment. */
static void region_drop_vars(RegionScan* rs) {
    uint32_t w = 0;
    for (uint32_t i = 0; i < rs->letCount; i++) {
        if (rs->lets[i].isVar) {
            if (rs->lets[i].name) free(rs->lets[i].name);
            continue;
        }
        rs->lets[w++] = rs->lets[i];
    }
    rs->letCount = w;
}

static void parse_block(Compiler* c) {
    adv(c); /* '{' */

    begin_scope(c);
    RegionScan rs = {0};
    Lexer scanLx = c->lx;
    scan_region(&scanLx, 1, &rs);
    if (rs.err) exit(1); /* lexer error already reported */
    region_drop_vars(&rs);
    enter_region(c, &rs);
    free(rs.fns);
    free(rs.lets);

    while (tok(c, 0).type != TOK_RBRACE && tok(c, 0).type != TOK_EOF)
        parse_statement(c);
    Token r = adv(c); /* '}' */
    if (r.type != TOK_RBRACE) cerror(r.pos, "expected '}'");
    c->lx.afterBlock = 1; /* a '/' now opens a regex literal
                             (statement position) */
    /* a captured block binding keeps living in an open cell pointing into
     * this frame; closing here (before the pop) detaches it so later
     * blocks reusing the same slots can't alias it. Loops emit their own
     * close at the iteration boundary; a second close is a no-op. */
    emit(c, OP_CLOSE_SLOTS, c->scope->entry, 0);
    end_scope(c);
}

/*
 * Textual declaration: the binding usually already exists (region prescan
 * created it with undefined), so this position only assigns. const keeps
 * its compile-time no-reassignment check via the binding's isConst flag.
 */
static void parse_declaration(Compiler* c) {
    Token kw = adv(c);
    int isConst = 0, isVarDecl = 0;
    if (kw.id) {
        isConst = strcmp(kw.id, "const") == 0;
        isVarDecl = strcmp(kw.id, "var") == 0;
        free(kw.id);
    }

    for (;;) {
        Token first = tok(c, 0);
        if (first.type == TOK_ERROR) exit(1);

        if (first.type == TOK_LBRACE || first.type == TOK_LBRACKET) {
            /* destructuring declarator: pattern first, then '=', then the
             * initializer — compiled leaf-by-leaf in source order */
            adv(c);
            struct PNode* pat = parse_pattern_build(c, first.type == TOK_LBRACE, 0);
            Token eq = adv(c);
            if (eq.type == TOK_ERROR) exit(1);
            if (eq.type != TOK_ASSIGN)
                cerror(eq.pos, "SyntaxError: destructuring declaration requires "
                               "an initializer");
            parse_assignment(c); /* the whole pattern's source value */
            emit_pattern(c, pat, isConst, isVarDecl);
            pnode_free(pat);
        } else if (first.type == TOK_ID) {
            Token name = adv(c);
            if (is_reserved(name.id))
                cerror(name.pos, "SyntaxError: '%s' is reserved", name.id);

            int hasInit = tok(c, 0).type == TOK_ASSIGN;
            /* var's slot is hoisted to the region base (block depth
             * irrelevant); lexical names stay scope-locked */
            Binding* b = isVarDecl ? find_binding(c, name.id)
                                   : find_binding_in_scope(c, name.id);

            if (b) {
                /* prescanned: slot is live; textual site is an assignment */
                if (b->isConst && !hasInit)
                    cerror(name.pos, "SyntaxError: const '%s' requires an initializer", name.id);
                if (!hasInit && !b->isVar) {
                    /* `let x;` — the declaration itself initializes the
                     * binding to undefined (spec): end the TDZ window,
                     * or the seed would leak as a ReferenceError on
                     * every later read */
                    emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
                    emit(c, OP_SET_LOCAL, b->slot, 0);
                    emit(c, OP_POP, 0, 0);
                }
                if (hasInit) {
                    adv(c);
                    size_t initPos = tok(c, 0).pos;
                    if (tok(c, 0).type == TOK_ID && str_is(tok(c, 0), "class"))
                        c->classNameHint = xstrdup(name.id);
                    parse_assignment(c);
                    if (c->classNameHint) { free(c->classNameHint); c->classNameHint = NULL; }
                    emit_infer_fn_name_top(c, initPos, name.id, UINT32_MAX);
                    emit(c, OP_SET_LOCAL, b->slot, 0);
                    emit(c, OP_POP, 0, 0); /* declarations are statements */
                }
                free(name.id);
            } else {
                /* fallback: declaration the scanner missed (defensive path) */
                if (isConst && !hasInit)
                    cerror(name.pos, "SyntaxError: const '%s' requires an initializer", name.id);
                if (hasInit) {
                    adv(c);
                    size_t initPos = tok(c, 0).pos;
                    if (tok(c, 0).type == TOK_ID && str_is(tok(c, 0), "class"))
                        c->classNameHint = xstrdup(name.id);
                    parse_assignment(c);
                    if (c->classNameHint) { free(c->classNameHint); c->classNameHint = NULL; }
                    emit_infer_fn_name_top(c, initPos, name.id, UINT32_MAX);
                } else {
                    emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
                }
                declare_binding(c, name.pos, name.id, isConst, isVarDecl); /* takes ownership */
            }
        } else {
            cerror(first.pos, "expected identifier in declaration");
        }

        if (tok(c, 0).type == TOK_COMMA) {
            adv(c);
            continue;
        }
        break;
    }

    stmt_semi(c);
}

static void parse_if(Compiler* c) {
    free(adv(c).id); /* 'if' */

    Token lp = adv(c);
    if (lp.type != TOK_LPAREN) cerror(lp.pos, "expected '(' after 'if'");
    parse_expression(c);
    Token rp = adv(c);
    if (rp.type != TOK_RPAREN) cerror(rp.pos, "expected ')' after if-condition");

    uint32_t jElse = emit(c, OP_JMP_IF_FALSE, 0, 0);
    parse_body(c);

    if (str_is(tok(c, 0), "else")) {
        free(adv(c).id);
        uint32_t jEnd = emit(c, OP_JMP, 0, 0);
        patch_jump(c, jElse);
        parse_body(c); /* covers `else if`: body -> if-statement */
        patch_jump(c, jEnd);
    } else {
        patch_jump(c, jElse);
    }
}

static void parse_while(Compiler* c) {
    free(adv(c).id); /* 'while' */

    uint32_t start = c->unit->codeCount;

    Token lp = adv(c);
    if (lp.type != TOK_LPAREN) cerror(lp.pos, "expected '(' after 'while'");
    parse_expression(c);
    Token rp = adv(c);
    if (rp.type != TOK_RPAREN) cerror(rp.pos, "expected ')' after while-condition");

    uint32_t jEnd = emit(c, OP_JMP_IF_FALSE, 0, 0);

    if (c->loopDepth >= 64) m_fatal("loop nesting too deep");
    uint32_t entryLocals = c->localCount; /* loop-body bindings start here */
    LoopCtx* ctx = &c->loops[c->loopDepth++];
    ctx->start = start;   /* continue re-evaluates the condition, per spec */
    ctx->isSwitch = 0;
    ctx->isBlock = 0;
    ctx->nBreaks = 0;
    ctx->nConts = 0;
    ctx->contFloor = entryLocals;
    ctx->breakFloor = entryLocals;
    ctx->closeFloor = entryLocals;
    ctx->seq = c->seqCounter++;
    ctx->iterSlot = -1;
    ctx->iterAsync = 0;

    parse_body(c);

    patch_conts(c, ctx, start);

    /* per-iteration `let` semantics: close cells captured this iteration,
     * so each iteration's closures keep their value and a fresh cell is
     * created next time. (var-in-loop gains the same behavior — a
     * documented deviation, fine for the bundle shapes we target.) */
    emit(c, OP_CLOSE_SLOTS, entryLocals, 0);
    emit(c, OP_JMP, start, 0);
    patch_jump(c, jEnd);
    for (uint32_t i = 0; i < ctx->nBreaks; i++)
        c->unit->code[ctx->breaks[i]].a = c->unit->codeCount; /* break exits here */
    c->loopDepth--;
}

/*
 * do body while (cond); — the body precedes the condition, so it runs at
 * least once. continue re-evaluates the condition (per spec); break and
 * continue unwind at the jump site as with while.
 */
static void parse_do(Compiler* c) {
    free(adv(c).id); /* 'do' */

    if (c->loopDepth >= 64) m_fatal("loop nesting too deep");
    uint32_t entryLocals = c->localCount;
    LoopCtx* ctx = &c->loops[c->loopDepth++];
    ctx->start = 0; /* continue target is patched after the body */
    ctx->isSwitch = 0;
    ctx->isBlock = 0;
    ctx->nBreaks = 0;
    ctx->nConts = 0;
    ctx->contFloor = entryLocals;
    ctx->breakFloor = entryLocals;
    ctx->closeFloor = entryLocals;
    ctx->seq = c->seqCounter++;
    ctx->iterSlot = -1;
    ctx->iterAsync = 0;

    uint32_t start = c->unit->codeCount;
    parse_body(c);

    /* the fall-through path and every continue land here: close this
     * iteration's cells, then re-probe the condition */
    emit(c, OP_CLOSE_SLOTS, entryLocals, 0);
    ctx->start = c->unit->codeCount;
    patch_conts(c, ctx, ctx->start);

    Token kw = adv(c);
    if (!str_is(kw, "while")) cerror(kw.pos, "expected 'while' after do-body");
    free(kw.id);
    Token lp = adv(c);
    if (lp.type != TOK_LPAREN) cerror(lp.pos, "expected '(' after 'while'");
    parse_expression(c);
    Token rp = adv(c);
    if (rp.type != TOK_RPAREN) cerror(rp.pos, "expected ')' after do-while condition");
    emit(c, OP_JMP_IF_TRUE, start, 0);
    /* spec ASI rule 3: the ';' after do-while's ')' is inserted even
     * without a line break — `do{}while(0) x=1` is one legal line, so
     * this site stays fully lenient (unlike every other terminator) */
    if (tok(c, 0).type == TOK_SEMI) adv(c);

    for (uint32_t i = 0; i < ctx->nBreaks; i++)
        c->unit->code[ctx->breaks[i]].a = c->unit->codeCount;
    c->loopDepth--;
}

/* Jumping out of a loop must not skip the block cleanup the fall-through
 * path emits: restore the stack (POP_N to the loop's floor) and close any
 * cells captured this iteration, at the jump site itself. */
static void emit_loop_unwind(Compiler* c, LoopCtx* ctx, int isBreak) {
    uint32_t floor = isBreak ? ctx->breakFloor : ctx->contFloor;
    uint32_t delta = c->localCount - floor;
    emit(c, OP_CLOSE_SLOTS, ctx->closeFloor, 0); /* harmless if nothing open */
    if (delta) emit(c, OP_POP_N, delta, 0);
}

/* an abrupt completion (return/break/continue) out of the body
 * must close every enclosing for-of iterator it abandons, innermost
 * first, with the per-iteration finally wrappers interleaved in exactly
 * the unwinding order — node's semantics. Both the enclosing loops and
 * the finally wrappers are stacks in push order, so one sequence number
 * merges them; the walk stops at the target construct's sequence number
 * (everything strictly inside the abandoned region runs, everything at
 * or outside the target does not). The `yield` return-completion thunk
 * runs the same sequence with the frame boundary as its target — only
 * the pending finallys flushed before, which silently dropped every
 * lexically active loop iterator on a return() resume. */
static void emit_close_loop_slot(Compiler* c, const LoopCtx* l) {
    if (l->iterSlot < 0) return;
    if (l->iterAsync) {
        emit(c, OP_AFOR_CLOSE, (uint32_t)l->iterSlot, 0); /* non-throw */
        emit(c, OP_AWAIT, 0, 0);
        emit(c, OP_ITER_CLOSE_END, 0, 0);
    } else {
        emit(c, OP_ITER_CLOSE, (uint32_t)l->iterSlot, 0); /* non-throw */
        emit(c, OP_ITER_CLOSE_END, 0, 0);
    }
}

/* targetSeq = the seq of the construct being escaped (break/continue);
 * UINT32_MAX = the frame boundary (return): everything still on the
 * stacks runs. Every construct strictly inside the abandoned region
 * executes, innermost first; anything at (target) or outside it does
 * not. Both stacks are push-ordered, so one counter merges them. */
static void emit_abrupt_unwind(Compiler* c, uint32_t targetSeq) {
    uint32_t li = (uint32_t)c->loopDepth, fi = c->finallyCount,
             pi = c->patCloseCount;
    for (;;) {
        uint32_t lseq = li > 0 ? c->loops[li - 1].seq : 0;
        uint32_t fseq = fi > 0 ? c->finallySeq[fi - 1] : 0;
        uint32_t pseq = pi > 0 ? c->patCloseSeq[pi - 1] : 0;
        int lIn = li > 0 && (targetSeq == UINT32_MAX || lseq > targetSeq);
        int fIn = fi > 0 && (targetSeq == UINT32_MAX || fseq > targetSeq);
        int pIn = pi > 0 && (targetSeq == UINT32_MAX || pseq > targetSeq);
        if (pIn && pseq >= lseq && pseq >= fseq) {
            /* an in-flight pattern iterator: close it with the
             * pending completion (non-throw semantics — close errors
             * propagate, non-object results TypeError; spec's
             * IteratorClose with a return completion). The pattern's
             * own parked abrupt handler must not re-fire on the
             * close's error — pop it first, the same disarm the
             * finally arm does for its wrapper (             * double-finally law). */
            emit(c, OP_POP_HANDLER, 0, 0);
            emit(c, OP_ITER_CLOSE, (uint32_t)c->patCloseSlots[pi - 1], 0);
            emit(c, OP_ITER_CLOSE_END, 0, 0);
            pi--; /* local walk only — patCloseCount is owned by the
                     pattern walks that push it                       */
        } else if (lIn && lseq >= fseq) {
            emit_close_loop_slot(c, &c->loops[li - 1]);
            li--;
        } else if (fIn) {
            /* (the double-finally fix): the wrapper runs
             * inline here — its abrupt completion must land in the
             * outer handlers, never re-enter this try's relay (which
             * would run the same finally a second time). Disarm this
             * try's handler first; the fseq > targetSeq predicate in
             * the loop condition is exactly "the jump exits this
             * try", so the pop and the inline call stay paired. */
            emit(c, OP_POP_HANDLER, 0, 0);
            emit_finally_call(c, c->finallyFns[fi - 1]);
            fi--; /* local walk only — finallyCount is a compile-time
                     nesting counter owned by the try statements that
                     push it; each abrupt exit emits its own path's
                     wrappers, the fall-through path emits its own. */
        } else {
            break; /* everything left is at or outside the target */
        }
    }
}

static void parse_break(Compiler* c) {
    Token kw = adv(c); /* 'break' */
    free(kw.id);
    if (c->inFinallyWrapper)
        cerror(kw.pos, "SyntaxError: 'break' inside finally is not in "
                       "the Mikro profile");
    if (tok(c, 0).type == TOK_ID && !tok(c, 0).nlb) {
        /* `break target` — resolve the labelled context (the label
         * must start on break's line: restricted production) */
        Token lbl = adv(c);
        if (c->lcount == 0)
            cerror(lbl.pos, "SyntaxError: Undefined label '%s'", lbl.id);
        int found = -1;
        for (int i = c->lcount - 1; i >= 0; i--)
            if (strcmp(c->labels[i].name, lbl.id) == 0) { found = i; break; }
        if (found < 0)
            cerror(lbl.pos, "SyntaxError: Undefined label '%s'", lbl.id);
        if (!c->labels[found].breakable)
            cerror(lbl.pos,
                   "SyntaxError: Illegal break target '%s' "
                   "(not a loop or a block)", lbl.id);
        LoopCtx* ctx = &c->loops[c->labels[found].depthBase];
        emit_abrupt_unwind(c, ctx->seq);
        if (ctx->nBreaks >= 64) m_fatal("too many breaks in one loop");
        emit_loop_unwind(c, ctx, 1);
        uint32_t j = emit(c, OP_JMP, 0, 0);
        ctx->breaks[ctx->nBreaks++] = j;
        free(lbl.id);
        stmt_semi(c);
        return;
    }
    /* unlabeled break: nearest loop-or-switch — labelled blocks (isBlock)
     * are invisible to it, per spec */
    int idx = c->loopDepth - 1;
    while (idx >= 0 && c->loops[idx].isBlock) idx--;
    if (idx < 0)
        cerror(kw.pos, "SyntaxError: Illegal 'break' outside loop");
    LoopCtx* ctx = &c->loops[idx];
    if (ctx->nBreaks >= 64) m_fatal("too many breaks in one loop");
    emit_abrupt_unwind(c, ctx->seq);
    emit_loop_unwind(c, ctx, 1);
    uint32_t j = emit(c, OP_JMP, 0, 0);
    ctx->breaks[ctx->nBreaks++] = j;
    stmt_semi(c);
}

static void parse_continue(Compiler* c) {
    Token kw = adv(c); /* 'continue' */
    free(kw.id);
    if (c->inFinallyWrapper)
        cerror(kw.pos, "SyntaxError: 'continue' inside finally is not in "
                       "the Mikro profile");
    if (tok(c, 0).type == TOK_ID && !tok(c, 0).nlb) {
        /* `continue target` — the labelled loop's iteration boundary
         * (the label must start on continue's line: restricted) */
        Token lbl = adv(c);
        if (c->lcount == 0)
            cerror(lbl.pos, "SyntaxError: Undefined label '%s'", lbl.id);
        int found = -1;
        for (int i = c->lcount - 1; i >= 0; i--)
            if (strcmp(c->labels[i].name, lbl.id) == 0) { found = i; break; }
        if (found < 0)
            cerror(lbl.pos, "SyntaxError: Undefined label '%s'", lbl.id);
        LoopCtx* ctx = &c->loops[c->labels[found].depthBase];
        if (!c->labels[found].breakable || ctx->isSwitch)
            cerror(lbl.pos,
                   "SyntaxError: Illegal continue target '%s' "
                   "(not an iteration statement)", lbl.id);
        emit_abrupt_unwind(c, ctx->seq);
        if (ctx->nConts >= 64) m_fatal("too many continues in one loop");
        emit_loop_unwind(c, ctx, 0);
        uint32_t j = emit(c, OP_JMP, 0, 0);
        ctx->conts[ctx->nConts++] = j;
        free(lbl.id);
        stmt_semi(c);
        return;
    }
    if (c->loopDepth == 0)
        cerror(kw.pos, "SyntaxError: Illegal 'continue' outside loop");
    /* continue binds to the nearest iteration statement — a switch between
     * the statement and its loop is transparent (break binds to it,
     * continue does not) */
    int idx = c->loopDepth - 1;
    while (idx >= 0 && c->loops[idx].isSwitch) idx--;
    if (idx < 0)
        cerror(kw.pos, "SyntaxError: Illegal 'continue' outside loop");
    LoopCtx* ctx = &c->loops[idx];
    if (ctx->nConts >= 64) m_fatal("too many continues in one loop");
    emit_abrupt_unwind(c, ctx->seq);
    emit_loop_unwind(c, ctx, 0);
    uint32_t j = emit(c, OP_JMP, 0, 0); /* target patched when known */
    ctx->conts[ctx->nConts++] = j;
    stmt_semi(c);
}

/* every loop form patches its continues exactly once, when the iteration
 * boundary address is known: while/for land on the condition, for-form
 * updates land at their update slots */
static void patch_conts(Compiler* c, LoopCtx* ctx, uint32_t target) {
    for (uint32_t i = 0; i < ctx->nConts; i++)
        c->unit->code[ctx->conts[i]].a = target;
    ctx->nConts = 0;
}

/* hidden binding names can't collide with user identifiers: they contain
 * a byte no lexer identifier can produce */

/* — is the initializer expression an IsAnonymousFunctionDefinition? —
 * Runs a full lexer over the initializer's source extent (like
 * compile_default_expr does) and recognizes the function-like head
 * shapes, each possibly nested inside any number of cover parens:
 * function (*) '(' ... anonymous function / generator
 * async function [*] '(' ... anonymous async function / generator
 * class [extends ...] '{' anonymous class
 * ident => ... single-param arrow
 * (... ) => ... arrow / cover parens around a def
 * named forms (function f, class C, async foo(x) ...) are not
 * anonymous. Deliberately conservative: unknown shapes answer false. */
static int anon_fn_lookahead(Compiler* f, int depth);
static int paren_arrow_or_cover(Compiler* f, int depth);

static void tok_free(Token* t) {
    if (t->id) { free(t->id); t->id = NULL; }
}

static int paren_arrow_or_cover(Compiler* f, int depth) {
    /* the opening '(' is already consumed: balance to the closer */
    size_t innerPos = f->lx.pos;
    int depthN = 1;
    for (;;) {
        Token t = adv(f);
        if (t.type == TOK_ERROR || t.type == TOK_EOF) { tok_free(&t); return 0; }
        if (t.type == TOK_LPAREN) depthN++;
        else if (t.type == TOK_RPAREN) {
            depthN--;
            if (depthN == 0) { tok_free(&t); break; }
        }
        tok_free(&t);
    }
    Token nx = adv(f);
    if (nx.type == TOK_ARROW) { tok_free(&nx); return 1; }
    tok_free(&nx);
    /* cover parens: the parenthesized expression must itself be a def;
     * rewind to the contents and classify them — the ring refills as
     * the scratch lexer re-reads from innerPos */
    f->lx.pos = innerPos;
    f->tcount = 0;
    return anon_fn_lookahead(f, depth + 1);
}

static int anon_fn_lookahead(Compiler* f, int depth) {
    if (depth > 8) return 0;
    Token t = adv(f);
    if (t.type == TOK_ERROR || t.type == TOK_EOF) { tok_free(&t); return 0; }
    if (str_is(t, "function") || str_is(t, "async")) {
        int isAsync = str_is(t, "async");
        tok_free(&t);
        Token nx = adv(f);
        if (str_is(nx, "function")) {
            tok_free(&nx);
            Token nx2 = adv(f);
            if (nx2.type == TOK_LPAREN) { tok_free(&nx2); return 1; }
            /* function *(...) — anonymous generator */
            if (nx2.type == TOK_STAR) {
                tok_free(&nx2);
                Token nx3 = adv(f);
                int ok = nx3.type == TOK_LPAREN;
                tok_free(&nx3);
                return ok;
            }
            tok_free(&nx2);
            return 0; /* named */
        }
        if (isAsync) {
            if (nx.type == TOK_ID) {
                tok_free(&nx);
                Token nx2 = adv(f);
                int ok = nx2.type == TOK_ARROW;
                tok_free(&nx2);
                return ok; /* async x => ... */
            }
            if (nx.type == TOK_LPAREN) { tok_free(&nx); return paren_arrow_or_cover(f, depth); }
            tok_free(&nx);
            return 0;
        }
        /* plain function */
        if (nx.type == TOK_LPAREN) { tok_free(&nx); return 1; }
        if (nx.type == TOK_STAR) {
            tok_free(&nx);
            Token nx2 = adv(f);
            int ok = nx2.type == TOK_LPAREN;
            tok_free(&nx2);
            return ok; /* function *(...) */
        }
        tok_free(&nx);
        return 0; /* named */
    }
    if (str_is(t, "class")) {
        tok_free(&t);
        Token nx = adv(f);
        int ok = nx.type == TOK_LBRACE || str_is(nx, "extends");
        tok_free(&nx);
        return ok;
    }
    if (t.type == TOK_ID) {
        if (str_is(t, "async")) { tok_free(&t); return 0; }
        tok_free(&t);
        Token nx = adv(f);
        int ok = nx.type == TOK_ARROW; /* single-param arrow */
        tok_free(&nx);
        return ok;
    }
    if (t.type == TOK_LPAREN) {
        tok_free(&t);
        return paren_arrow_or_cover(f, depth);
    }
    tok_free(&t);
    return 0;
}

/* spec IsAnonymousFunctionDefinition + SetFunctionName, applied at a
 * binding site whose rhs just emitted: peek-top variant. rhsPos points
 * at the rhs's first token; poolIdx is a pool entry carrying the name
 * (pass UINT32_MAX to mint one from nameText) */
void emit_infer_fn_name_top(Compiler* c, size_t rhsPos,
                                   const char* nameText, uint32_t poolIdx) {
    if (!is_anonymous_fn_def_at(c, rhsPos)) return;
    uint32_t p = poolIdx;
    if (p == UINT32_MAX)
        p = pool_add(c, m_ptr_value(m_string_new(nameText,
                                                (uint32_t)strlen(nameText))));
    emit(c, OP_INFER_FN_NAME_TOP, 0, p);
}

int is_anonymous_fn_def_at(Compiler* c, size_t pos) {
    /* A template-headed rhs: the opening segment's token pos points one
     * past the backtick (the segment scan starts after the opener), so
     * a re-lex from there would begin mid-template and print a spurious
     * "unexpected character" . Only a template's first segment
     * has '`' at pos-1 — back up exactly then. */
    if (pos > 0 && c->lx.src[pos - 1] == '`') pos--;
    Compiler f = {0};
    f.restSlot = 0xFFFFFFFFu; f.selfSlot = 0xFFFFFFFFu; f.paramTdzFloor = 0xFFFFFFFFu;
    f.prog = c->prog;
    f.defIdx = 0; /* the husk is never used — we never emit */
    lex_init(&f.lx, c->lx.src, c->lx.len);
    f.lx.pos = pos;
    int ok = anon_fn_lookahead(&f, 0);
    for (int i = 0; i < f.tcount; i++) {
        if (f.buf[i].id) free(f.buf[i].id);
    }
    return ok;
}

/* compile a recorded default expression: child lexer from its offset,
 * emitting into the current unit with the live binding table, then the
 * parent's lexer and queue resume untouched */
void compile_default_expr(Compiler* c, size_t pos) {
    /* A template-headed default (`f = `text``): the opening segment's
     * token pos points one past the backtick (the segment scan starts
     * after the opener), so a re-lex from there would begin mid-
     * template. Only a template's first segment has '`' at pos-1 —
     * back up exactly then. Fixes deferred parameter defaults, pattern
     * (leaf) defaults, and class-field initializers alike. */
    if (pos > 0 && c->lx.src[pos - 1] == '`') pos--;

    Lexer saveLx = c->lx;
    Token saveBuf[4];
    int saveT = c->tcount;
    memcpy(saveBuf, c->buf, sizeof saveBuf);

    Lexer nlx = {0}; /* belt and braces: lex_init zeroes the whole
                      * struct now; this {0} predates that and stays */
    lex_init(&nlx, c->lx.src, c->lx.len);
    nlx.pos = pos;
    c->lx = nlx;
    c->tcount = 0;

    parse_assignment(c);

    /* queued lookahead the sub-parse didn't consume belongs to the child
     * stream; the tokens own their id buffers, freed here */
    for (int i = 0; i < c->tcount; i++)
        if (c->buf[i].id) free(c->buf[i].id);
    c->lx = saveLx;
    c->tcount = saveT;
    memcpy(c->buf, saveBuf, sizeof saveBuf);
}

/* The parent stream advance for a class-field initializer:
 * run the real assignment parser on a scratch compiler so the advance is
 * exactly where the expression ends — the token-level predicate this
 * replaces could not see class-head/heritage continuations across lines.
 * The scratch registers a discarded FnDef husk; its emitted code belongs to
 * no frame and never runs. The caller's stream adopts the scratch's lexer
 * position and lookahead buffer — the same adoption pattern FK_METHOD
 * children use at the end of their compiles. */
void default_expr_skip(Compiler* parent, size_t pos) {
    Compiler f = {0}; f.restSlot = 0xFFFFFFFFu; f.selfSlot = 0xFFFFFFFFu; f.paramTdzFloor = 0xFFFFFFFFu;
    f.prog = parent->prog;
    f.enclosing = parent;
    f.isFunction = 0;
    f.privTable = parent->privTable; /* private names see the class */
    /* the field-initializer re-lex must accept (and emit,
     * harmlessly, into the never-run husk) super references — the
     * initializer's real compile happens at constructor time with the
     * constructor's home */
    f.superHome = 1;
    f.defIdx = register_fndef(parent, "field-init probe");
    f.unit = calloc(1, sizeof(Program));
    if (!f.unit) m_fatal("out of memory");
    parent->prog->functions[f.defIdx].code = f.unit; /* husk, but rooted */
    /* A template-headed default: the first segment's token pos points
     * one past the backtick — back up over it (; same law as
     * is_anonymous_fn_def_at and compile_default_expr). */
    if (pos > 0 && parent->lx.src[pos - 1] == '`') pos--;
    lex_init(&f.lx, parent->lx.src, parent->lx.len);
    f.lx.pos = pos;
    parse_assignment(&f);
    parent->lx = f.lx; /* final position adopts */
    parent->tcount = f.tcount;
    for (int i = 0; i < f.tcount; i++) {
        parent->buf[i] = f.buf[i]; /* ownership passes */
        f.buf[i].id = NULL; /* do not double-free with the scratch drain */
    }
}

/* collect phase: declare every leaf the region prescan didn't already
 * create, as undefined pushes above the hidden source. Fresh slots sit in
 * one contiguous run; prescanned leaves keep their region slots. Duplicate
 * leaf names are a SyntaxError, exactly like duplicate declarators. */
static void splice_unit(Program* dst, Program* scratch) {
    if (scratch->codeCount == 0) {
        free(scratch->code);
        free(scratch->pool);
        free(scratch);
        return;
    }
    uint32_t codeAt = dst->codeCount;
    uint32_t poolAt = dst->poolCount;

    if (scratch->poolCount) {
        dst->pool = realloc(dst->pool,
                            sizeof(MValue) * (size_t)(poolAt + scratch->poolCount));
        if (!dst->pool) m_fatal("out of memory");
        memcpy(dst->pool + poolAt, scratch->pool,
               sizeof(MValue) * (size_t)scratch->poolCount);
        dst->poolCount += scratch->poolCount;
    }

    dst->code = realloc(dst->code,
                        sizeof(Instr) * (size_t)(codeAt + scratch->codeCount));
    if (!dst->code) m_fatal("out of memory");
    for (uint32_t i = 0; i < scratch->codeCount; i++) {
        Instr in = scratch->code[i];
        switch (in.op) {
            /* every pool-consuming opcode (the SIGSEGV class:
             * the whitelist enumerates every opcode that may carry
             * pool refs: switch bodies and for updates splice with
             * stale pool indices — an undeclared assignment inside a
             * switch case read pool[0], a number, as its name string
             * and died; OP_NEW_REGEXP carries two
             * pool refs; the PUSH_CONST fusions carry one or both) */
            case OP_CONST:
            case OP_CONST_RETURN:
            case OP_GET_PROP:
            case OP_SET_PROP:
            case OP_INIT_FIELD:
            case OP_DELETE_PROP:
            case OP_INC_PROP:
            case OP_INC_PROP_NEW:
            case OP_OBJ_PUSH:
            case OP_GET_GLOBAL_DYNAMIC:
            case OP_SET_GLOBAL_DYNAMIC:
            case OP_PUSH_CONST_LOCAL:
                in.a += poolAt;
                break;
            case OP_NEW_REGEXP:
            case OP_PUSH_CONST_CONST:
                in.a += poolAt;
                in.b += poolAt;
                break;
            case OP_PUSH_LOCAL_CONST:
                in.b += poolAt;
                break;
            case OP_JMP:
            case OP_JMP_IF_FALSE:
            case OP_JMP_IF_TRUE:
                in.a += codeAt;
                break;
            default:
                break;
        }
        dst->code[codeAt + i] = in;
    }
    dst->codeCount += scratch->codeCount;
    free(scratch->code);
    free(scratch->pool);
    free(scratch);
}

/*
 * for (init; cond; upd) body — classic
 * for (const x of expr) body — arrays and strings only (profile)
 *
 * Classic layout: [init] start:cond JMP_FALSE end / body / upd: close,upd
 * jmp start / end: header-pop. close fires before upd so captured loop
 * variables keep the value the closure saw (per-iteration binding, as
 * with while). Continue targets upd; break unwinds at the jump site.
 *
 * for-of desugars to a hidden index loop; x is a fresh binding per
 * iteration, so closures capture per-iteration values. Non-iterables
 * iterate zero times (documented deviation; spec throws TypeError).
 */
/* the ForIn/OfHeadEvaluation TDZ (spec 13.7.5.12 steps 2–3): the
 * head's bound names are declared uninitialized in the header scope
 * before the iterable's evaluation, so reads inside it throw
 * ReferenceError (node-probed; the lexical TDZ seeds M_UNINITIALIZED
 * and OP_TDZ_LOCAL does the rest). var heads don't TDZ; an
 * assignment-position head is not a declaration. The header scope
 * closes at the loop's end and drops these shadows, so post-loop
 * reads resolve the enclosing scope as usual. */
static void emit_for_head_tdz(Compiler* c, struct PNode* patTree,
                              int isConst, size_t pos) {
    for (struct PNode* n = patTree->child; n; n = n->next) {
        if (n->isPattern) {
            emit_for_head_tdz(c, n, isConst, pos);
            continue;
        }
        if (!n->name) continue; /* an elision binds nothing */
        char* nm = strdup(n->name);
        emit(c, OP_CONST, pool_add(c, M_UNINITIALIZED), 0);
        declare_binding(c, pos, nm, isConst, 0); /* ownership taken */
    }
}

static void parse_for(Compiler* c) {
    free(adv(c).id); /* 'for' */
    int isForAwait = 0;
    if (str_is(tok(c, 0), "await")) {
        /* for await (const x of src) — the async-iteration consumer
         * . Legal in async bodies only (node's own
         * stance for a bare await); every step's suspension rides the
         * enclosing async frame's OP_AWAIT */
        if (!c->isAsync)
            cerror(tok(c, 0).pos,
                   "SyntaxError: await is only valid in async functions "
                   "and async generators");
        isForAwait = 1;
        adv(c); /* 'await' */
    }
    Token lp = adv(c);
    if (lp.type != TOK_LPAREN) cerror(lp.pos, "expected '(' after 'for'");

    if (c->loopDepth >= 64) m_fatal("loop nesting too deep");
    LoopCtx* ctx = &c->loops[c->loopDepth++];
    ctx->seq = c->seqCounter++;
    ctx->iterSlot = -1;
    ctx->iterAsync = 0;

    /* the for-statement's scope, open from the start: pattern inits probed
     * below must declare into it, so `for (let {a} = ...)` shadows outer
     * bindings instead of assigning into them */
    uint32_t preHeader = c->localCount;
    begin_scope(c);

    /* for-of detection: decl-keyword (id | pattern) ... 'of'. A pattern
     * declarator is for-of only when 'of' follows the closing bracket —
     * `for (let {a} = o;;)` stays classic, with the pattern init parsed
     * here since the probe already consumed those tokens. */
    int isOf = 0;
    int isIn = 0;
    int patInitDone = 0;
    struct PNode* patTree = NULL;
    int patElemConst = 0;
    int patElemVar = 0;
    int patIsElement = 0;
    int patIsAssign = 0; /* assignment-position head: stores through */

    if (tok(c, 0).type == TOK_ID && is_decl_keyword(tok(c, 0).id)) {
        if (tok(c, 1).type == TOK_ID) {
            isOf = str_is(tok(c, 2), "of");
            isIn = str_is(tok(c, 2), "in");
        } else if (tok(c, 1).type == TOK_LBRACE || tok(c, 1).type == TOK_LBRACKET) {
            Token kw = adv(c);
            patElemConst = strcmp(kw.id, "const") == 0;
            patElemVar = strcmp(kw.id, "var") == 0;
            free(kw.id);
            Token open = adv(c);
            if (open.type == TOK_ERROR) exit(1);
            patTree = parse_pattern_build(c, open.type == TOK_LBRACE, 0);
            isOf = str_is(tok(c, 0), "of");
            isIn = str_is(tok(c, 0), "in");
            if (isIn)
                cerror(tok(c, 0).pos, "SyntaxError: for-in needs a plain identifier (profile)");
            if (isOf) {
                patIsElement = 1; /* 'of' still in the stream; of-flow eats it */
            } else {
                /* classic init through a pattern: finish the declarator */
                Token eq = adv(c);
                if (eq.type == TOK_ERROR) exit(1);
                if (eq.type != TOK_ASSIGN)
                    cerror(eq.pos, "SyntaxError: destructuring declaration "
                                   "requires an initializer");
                parse_assignment(c);
                emit_pattern(c, patTree, patElemConst, patElemVar);
                pnode_free(patTree);
                patTree = NULL;
                patInitDone = 1;
                Token semi = adv(c);
                if (semi.type != TOK_SEMI)
                    cerror(semi.pos, "expected ';' in for header");
            }
        }
    }
    if (!isOf && !isIn && (tok(c, 0).type == TOK_LBRACE ||
                           tok(c, 0).type == TOK_LBRACKET)) {
        /* assignment-position head: `for ({x} of src)`, `for ([a] of src)`,
         * `for ({x} in obj)` — the same cover-grammar law as
         * `({x} = v)` one statement up. The balanced probe reads the
         * token after the closer; `of` makes it a for-of head */
        int isForOf = forof_after_pattern(c, tok(c, 0).pos, tok(c, 0).type);
        if (isForOf == 1) {
            Token open = adv(c);
            if (open.type == TOK_ERROR) exit(1);
            patTree = parse_pattern_build(c, open.type == TOK_LBRACE, 0);
            patIsAssign = 1;
            patIsElement = 0;
            isOf = 1;
        } else if (isForOf == 2) {
            cerror(tok(c, 0).pos,
                   "SyntaxError: for-in needs a plain identifier (profile)");
        }
    }
    if (!isOf && !isIn && str_is(tok(c, 1), "of") && !patInitDone)
        cerror(tok(c, 1).pos,
               "SyntaxError: for-of needs a let/const declaration (profile)");
    if (!isOf && !isIn && str_is(tok(c, 1), "in") && !patInitDone)
        cerror(tok(c, 1).pos,
               "SyntaxError: for-in needs a let/const declaration (profile)");

    uint32_t endJump = 0;
    int haveCond = 0;
    int forInRawSlot = -1;      /* the for-in collection filter ($itraw) */
    uint32_t forInSkipAt = 0;   /* the live-deletion skip jump site    */

    if (isOf || isIn) {
        int elemConst;
        int elemVar;
        size_t elPos;
        char* elName = NULL; /* owned; becomes the plain-id element binding */
        Binding* it = NULL;
        if (isIn) {
            Token kw = adv(c);
            elemConst = strcmp(kw.id, "const") == 0;
            elemVar = strcmp(kw.id, "var") == 0;
            free(kw.id);
            Token el = adv(c);
            if (el.type == TOK_ERROR) exit(1);
            if (el.type != TOK_ID)
                cerror(el.pos, "expected binding in for-in (a plain identifier, profile shape)");
            if (is_reserved(el.id))
                cerror(el.pos, "SyntaxError: '%s' is reserved", el.id);
            elName = el.id; /* ownership: transfers at declare_binding below */
            elPos = el.pos;
            free(adv(c).id); /* 'in' */

            /* the head's binding sits in TDZ until the iterable's
             * evaluation completes (spec ForIn/OfHeadEvaluation) */
            if (!elemVar) {
                emit(c, OP_CONST, pool_add(c, M_UNINITIALIZED), 0);
                declare_binding(c, elPos, strdup(elName), elemConst, 0);
            }
            /* hidden $it = the object; the enum mint yields the keys */
            parse_expression(c);
            Token rpOf = adv(c);
            if (rpOf.type != TOK_RPAREN)
                cerror(rpOf.pos, "expected ')' after for-in collection");
            declare_binding(c, elPos, hidden_name(), 1, 0); /* $itraw */
            Binding* itRaw = find_binding(c, c->locals[c->localCount - 1].name);
            forInRawSlot = (int)itRaw->slot;
            /* for-in over undefined
             * or null enumerates nothing (spec — node: `for (const k
             * in undefined)` is a silent no-op); Object.keys throws
             * on it. Guard with a null-ish
             * loose-eq (matches undefined and null) and an empty array
             * on that branch */
            emit(c, OP_GET_LOCAL, itRaw->slot, 0);
            emit(c, OP_CONST, pool_add(c, M_NULL), 0);
            emit(c, OP_LOOSE_EQ, 0, 0);
            uint32_t forInGuard = emit(c, OP_JMP_IF_FALSE, 0, 0);
            emit(c, OP_NEWARR, 0, 0); /* the null-ish branch: [] */
            uint32_t forInJoin = emit(c, OP_JMP, 0, 0);
            patch_jump(c, forInGuard);
            /* the enumeration mint walks the whole prototype chain in
             * spec order (own integer indices ascending, then strings in
             * creation order — merged per level most-derived first,
             * shadowed keys yielded once) */
            emit(c, OP_FORIN_KEYS, (uint32_t)itRaw->slot, 0);
            patch_jump(c, forInJoin);
            declare_binding(c, elPos, hidden_name(), 1, 0); /* $it = Object.keys(...) */
            it = find_binding(c, c->locals[c->localCount - 1].name);
            /* jump into the shared index-loop tail; it->slot is the keys array */
            goto in_tail;
        }
        if (patIsAssign) {
            elemConst = 0; /* assignment head: no const-ness of its own */
            elemVar = 0;
            elPos = patTree->pos;
            free(adv(c).id); /* 'of' — 'in' was refused at detection */
        } else if (patIsElement) {
            elemConst = patElemConst;
            elemVar = patElemVar;
            elPos = patTree->pos;
            free(adv(c).id); /* 'of' */
        } else {
            Token kw = adv(c);
            elemConst = strcmp(kw.id, "const") == 0;
            elemVar = strcmp(kw.id, "var") == 0;
            free(kw.id);
            Token el = adv(c);
            if (el.type == TOK_ERROR) exit(1);
            if (el.type != TOK_ID) cerror(el.pos, "expected binding in for-of");
            if (is_reserved(el.id))
                cerror(el.pos, "SyntaxError: '%s' is reserved", el.id);
            elName = el.id; /* ownership: transfers at declare_binding below */
            elPos = el.pos;
            free(adv(c).id); /* 'of' */
        }

        /* the head's bound names sit in TDZ until the iterable's
         * evaluation completes (spec ForIn/OfHeadEvaluation) */
        if (!patIsAssign && !elemVar) {
            if (patTree) {
                emit_for_head_tdz(c, patTree, elemConst, elPos);
            } else if (elName) {
                emit(c, OP_CONST, pool_add(c, M_UNINITIALIZED), 0);
                declare_binding(c, elPos, strdup(elName), elemConst, 0);
            }
        }
        /* hidden: $it = collection value on stack becomes its slot */
        if (isOf && !isIn)
            parse_assignment(c);  /* for-of: AssignmentExpression — node
                                   * refuses for-of comma sources */
        else
            parse_expression(c);  /* for-in: Expression (comma legal) */
        Token rpOf = adv(c);
        if (rpOf.type != TOK_RPAREN)
            cerror(rpOf.pos, "expected ')' after for-of collection");
        declare_binding(c, elPos, hidden_name(), 1, 0);
        it = find_binding(c, c->locals[c->localCount - 1].name);
in_tail: ;

        emit(c, OP_CONST, pool_add(c, m_number_value(0.0)), 0);
        declare_binding(c, elPos, hidden_name(), 1, 0); /* $i = 0 */
        int iSlot = (int)c->localCount - 1;

        /* the protocol state local : M_UNDEFINED
         * in fast mode, the Symbol.iterator result for protocol objects.
         * OP_FOR_OPEN arms it (or throws node's not-iterable TypeError);
         * for-in flows in here too — its $it is always a keys array, so
         * open never leaves the fast path there. */
        emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
        declare_binding(c, elPos, hidden_name(), 1, 0); /* $iter */
        int iterSlot = (int)c->localCount - 1;
        if (isForAwait) {
            ctx->iterSlot = (int32_t)it->slot; /* the $ait slot  */
            ctx->iterAsync = 1;
            /* — the async shape: no fast path, no index
             * protocol, and never a floating operand across an await —
             * every value rides a hidden local ($res and $res2), so the
             * captures stay the same width round after round. Every step:
             * [$ait next()] -> $res (sync: the AsyncFromSyncIterator
             * wrap mints the wrap promise — ), [await] -> $res2,
             * then done/value read off $res2. Exactly one await per
             * step (the Await(nextResult) hop); the element value is
             * unwrapped inside the wrap (PromiseResolve(%Promise%, v)) —
             * no element await (the one-hop deviation removed in
             * ). The enclosing async frame's OP_AWAIT carries
             * every suspension; these arms hold no resume state of
             * their own. */
            (void)iSlot;
            emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
            declare_binding(c, elPos, hidden_name(), 1, 0); /* $sync */
            int syncSlot = (int)c->localCount - 1;
            emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
            declare_binding(c, elPos, hidden_name(), 1, 0); /* $res  */
            int resSlot = (int)c->localCount - 1;
            emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
            declare_binding(c, elPos, hidden_name(), 1, 0); /* $res2 */
            int res2Slot = (int)c->localCount - 1;
            emit(c, OP_AFOR_BOOT, it->slot, (uint32_t)syncSlot);

            uint32_t aHead = c->unit->codeCount;
            emit(c, OP_GET_LOCAL, (uint32_t)syncSlot, 0);
            uint32_t jAsync = emit(c, OP_JMP_IF_FALSE, 0, 0);
            emit(c, OP_AFOR_WRAP, it->slot, (uint32_t)resSlot);
            uint32_t jWrapDone = emit(c, OP_JMP, 0, 0);
            patch_jump(c, jAsync);
            emit(c, OP_AFOR_NEXT, it->slot, (uint32_t)resSlot);
            patch_jump(c, jWrapDone);
            emit(c, OP_GET_LOCAL, (uint32_t)resSlot, 0);
            emit(c, OP_AWAIT, 0, 0);
            emit(c, OP_STORE_LOCAL, (uint32_t)res2Slot, 0);
            emit(c, OP_GET_LOCAL, (uint32_t)res2Slot, 0);
            emit(c, OP_GET_PROP,
                 pool_add(c, m_ptr_value(m_string_ascii("done"))), 0);
            endJump = emit(c, OP_JMP_IF_TRUE, 0, 0);
            haveCond = 1;

            ctx->contFloor = c->localCount; /* $ait/$sync/$res/$res2 live */
            ctx->breakFloor = preHeader;
            ctx->closeFloor = c->localCount;
            ctx->isSwitch = 0;
            ctx->isBlock = 0;
            ctx->nBreaks = 0;
            ctx->nConts = 0;

            begin_scope(c); /* per-iteration element scope              */
            emit(c, OP_GET_LOCAL, (uint32_t)res2Slot, 0);
            emit(c, OP_GET_PROP,
                 pool_add(c, m_ptr_value(m_string_ascii("value"))), 0);
            /* no element await — the sync carriage unwraps the value
             * inside the wrap (PromiseResolve(%Promise%, v) fires at the
             * boot), the async carriage yields pre-awaited values; an
             * extra await here costs one job hop node does not spend
             * . The GET_PROP's pop+push leaves the value as
             * the element operand — the scope drops it with the body */
            if (patIsAssign) {
                /* abrupt during the head-pattern binding closes the
                 * outer iterator too (spec 13.7.5.13) */
                int pushH2 = (int)emit(c, OP_PUSH_HANDLER, 0, 0);
                pattern_assign_walk(c, patTree, 0); /* stores through */
                emit(c, OP_POP_HANDLER, 0, 0);
                uint32_t jPatOk = emit(c, OP_JMP, 0, 0);
                patch_at(c, (uint32_t)pushH2, c->unit->codeCount);
                emit(c, OP_AFOR_CLOSE, it->slot, 1); /* throw completion */
                emit(c, OP_AWAIT, 0, 1);              /* rejection -> sentinel */
                emit(c, OP_ITER_CLOSE_END, 0, 1);     /* completion stands */
                emit(c, OP_THROW, 0, 0);
                patch_jump(c, jPatOk);
                pnode_free(patTree);
                patTree = NULL;
            } else if (patIsElement) {
                /* abrupt during the head-pattern binding closes the
                 * outer iterator too (spec 13.7.5.13) */
                int pushH2 = (int)emit(c, OP_PUSH_HANDLER, 0, 0);
                emit_pattern(c, patTree, elemConst, elemVar);
                emit(c, OP_POP_HANDLER, 0, 0);
                uint32_t jPatOk = emit(c, OP_JMP, 0, 0);
                patch_at(c, (uint32_t)pushH2, c->unit->codeCount);
                emit(c, OP_AFOR_CLOSE, it->slot, 1); /* throw completion */
                emit(c, OP_AWAIT, 0, 1);              /* rejection -> sentinel */
                emit(c, OP_ITER_CLOSE_END, 0, 1);     /* completion stands */
                emit(c, OP_THROW, 0, 0);
                patch_jump(c, jPatOk);
                pnode_free(patTree);
                patTree = NULL;
            } else {
                /* a `var` head is a real var (function-scoped): the
                 * spec's var-reuse law makes the body's re-declaration
                 * the same binding (`for (var x of xs) { var x; }`
                 * binds the same function-scope slot) */
                declare_binding(c, elPos, elName, elemConst, elemVar);
            }

            /* the IteratorClose tier : an abrupt completion
             * out of the body (a throw) closes the iterator with the
             * throw completion — the pending error stands, the close's
             * own errors swallowed (spec: AsyncIteratorClose 5). */
            int pushH = (int)emit(c, OP_PUSH_HANDLER, 0, 0);
            parse_body(c);
            emit(c, OP_POP_HANDLER, 0, 0);
            uint32_t jAbruptOver = emit(c, OP_JMP, 0, 0);
            patch_at(c, (uint32_t)pushH, c->unit->codeCount);
            emit(c, OP_AFOR_CLOSE, it->slot, 1); /* throw completion */
            emit(c, OP_AWAIT, 0, 1);              /* rejection -> sentinel */
            emit(c, OP_ITER_CLOSE_END, 0, 1);     /* completion stands */
            emit(c, OP_THROW, 0, 0);
            patch_jump(c, jAbruptOver);

            emit(c, OP_CLOSE_SLOTS, ctx->closeFloor, 0);
            end_scope(c); /* drops the element + its operand slot       */

            ctx->start = c->unit->codeCount;
            patch_conts(c, ctx, ctx->start); /* continue: the unwind's
                POP_N cuts to contFloor; the loop head runs locals-only */
            emit(c, OP_JMP, aHead, 0);

            /* the done exit: the condition popped, locals hold all —
             * completion never closes (node's law) */
            if (haveCond) patch_jump(c, endJump);
            /* close the header scope's captured cells before the pop
             * (a header binding can be captured by a closure minted
             * inside the iterable — the TDZ rows) */
            emit(c, OP_CLOSE_SLOTS, preHeader, 0);
            end_scope(c); /* the header scope                             */
            uint32_t jOverClose2 = emit(c, OP_JMP, 0, 0);
            for (uint32_t i = 0; i < ctx->nBreaks; i++)
                c->unit->code[ctx->breaks[i]].a = c->unit->codeCount;
            /* the break path: emit_loop_unwind cut every site's stack;
             * the closer then the await (spec IteratorClose-for-await) */
            emit(c, OP_AFOR_CLOSE, it->slot, 0);
            emit(c, OP_AWAIT, 0, 0);
            emit(c, OP_ITER_CLOSE_END, 0, 0);
            patch_jump(c, jOverClose2);
            c->loopDepth--;
            return;
        }
        emit(c, OP_FOR_OPEN, it->slot, (uint32_t)iterSlot);
        ctx->iterSlot = (int32_t)iterSlot; /* $iter; the closing reads it */

        uint32_t start = c->unit->codeCount;
        emit(c, OP_GET_LOCAL, (uint32_t)iSlot, 0);
        /* the spec's array-iterator re-reads `length` every step —
         * pop() shrinks it mid-loop and the remaining indices vanish */
        emit(c, OP_FOR_LEN, (uint32_t)iterSlot, it->slot);
        emit(c, OP_LT, 0, 0);
        endJump = emit(c, OP_JMP_IF_FALSE, 0, 0);
        haveCond = 1;

        ctx->contFloor = c->localCount; /* keep header bindings alive */
        ctx->breakFloor = preHeader;
        ctx->closeFloor = c->localCount; /* per-iteration element scope */
        ctx->isSwitch = 0;
        ctx->isBlock = 0;
        ctx->nBreaks = 0;
        ctx->nConts = 0;

        /* per-iteration scope: the element binding is fresh each pass */
        begin_scope(c);
        emit(c, OP_FOR_ELEM, it->slot, (uint32_t)iSlot);
        if (isIn && !isOf) {
            /* live deletion skip: the target (the update emission point)
             * is patched once it is known */
            forInSkipAt = emit(c, OP_FORIN_HAS, (uint32_t)forInRawSlot, 0);
        }
        emit(c, OP_ITER_ELEM, (uint32_t)iterSlot, (uint32_t)iSlot);
        uint32_t doneJump = emit(c, OP_ITER_PEEK, 0, 0);
        if (patIsAssign) {
            /* abrupt during the head-pattern binding closes the
             * outer iterator too (spec 13.7.5.13) */
            int pushH2 = (int)emit(c, OP_PUSH_HANDLER, 0, 0);
            pattern_assign_walk(c, patTree, 0); /* stores through */
            emit(c, OP_POP_HANDLER, 0, 0);
            uint32_t jPatOk = emit(c, OP_JMP, 0, 0);
            patch_at(c, (uint32_t)pushH2, c->unit->codeCount);
            emit(c, OP_ITER_CLOSE, (uint32_t)iterSlot, 1); /* throw completion */
            emit(c, OP_ITER_CLOSE_END, 0, 1);
            emit(c, OP_THROW, 0, 0);
            patch_jump(c, jPatOk);
            pnode_free(patTree);
            patTree = NULL;
        } else if (patIsElement) {
            /* abrupt during the head-pattern binding closes the
             * outer iterator too (spec 13.7.5.13) */
            int pushH2 = (int)emit(c, OP_PUSH_HANDLER, 0, 0);
            emit_pattern(c, patTree, elemConst, elemVar);
            emit(c, OP_POP_HANDLER, 0, 0);
            uint32_t jPatOk = emit(c, OP_JMP, 0, 0);
            patch_at(c, (uint32_t)pushH2, c->unit->codeCount);
            emit(c, OP_ITER_CLOSE, (uint32_t)iterSlot, 1); /* throw completion */
            emit(c, OP_ITER_CLOSE_END, 0, 1);
            emit(c, OP_THROW, 0, 0);
            patch_jump(c, jPatOk);
            pnode_free(patTree);
            patTree = NULL;
        } else {
            /* a `var` head is a real var (see the async arm's note) */
            declare_binding(c, elPos, elName, elemConst, elemVar); /* takes ownership */
        }

        /* the IteratorClose tier : see the async arm — an
         * abrupt completion out of the body closes the iterator with
         * the throw completion; the pending error stands. */
        int pushH = (int)emit(c, OP_PUSH_HANDLER, 0, 0);
        parse_body(c);
        emit(c, OP_POP_HANDLER, 0, 0);
        uint32_t jAbruptOver = emit(c, OP_JMP, 0, 0);
        patch_at(c, (uint32_t)pushH, c->unit->codeCount);
        emit(c, OP_ITER_CLOSE, (uint32_t)iterSlot, 1); /* throw completion */
        emit(c, OP_ITER_CLOSE_END, 0, 1);
        emit(c, OP_THROW, 0, 0);
        patch_jump(c, jAbruptOver);

        /* x's cells close here; end_scope pops the element binding */
        emit(c, OP_CLOSE_SLOTS, ctx->closeFloor, 0);
        end_scope(c);

        /* the live-deletion skip jumps straight to the update */
        if (forInSkipAt)
            c->unit->code[forInSkipAt].b = c->unit->codeCount;

        /* continue lands between the update and the condition re-probe;
         * landing on the element reload instead would spin the loop on
         * the same index forever */
        ctx->start = c->unit->codeCount;
        patch_conts(c, ctx, ctx->start);
        emit(c, OP_FOR_STEP, it->slot, (uint32_t)iSlot);

        emit(c, OP_JMP, start, 0);

        /* the done exit (cond-false or the ITER_DONE sentinel) runs the
         * header scope pops then jumps over the closer — normal
         * completion never calls return() (node's law: only
         * the break path closes) */
        if (haveCond) patch_jump(c, endJump); /* cond-false runs header pop */
        patch_jump(c, doneJump);
        /* close the header scope's captured cells before the pop (a
         * header binding can be captured by a closure minted inside
         * the iterable — the TDZ rows) */
        emit(c, OP_CLOSE_SLOTS, preHeader, 0);
        end_scope(c); /* pops $it/$i/$iter/$len (also serves cond-false exit) */
        uint32_t jOverClose = emit(c, OP_JMP, 0, 0);
        for (uint32_t i = 0; i < ctx->nBreaks; i++)
            c->unit->code[ctx->breaks[i]].a = c->unit->codeCount;
        /* the break path's closer: the slot values survive below sp,
         * so OP_ITER_CLOSE can still see $iter (protocol only; a nop
         * for the fast containers whose $iter stays M_UNDEFINED) */
        emit(c, OP_ITER_CLOSE, (uint32_t)iterSlot, 0);
        emit(c, OP_ITER_CLOSE_END, 0, 0);
        patch_jump(c, jOverClose);
        c->loopDepth--;
        return;
    }

    /* classic for (header scope is already open; preHeader recorded above) */

    /* init */
    if (patInitDone) {
        /* pattern declarator handled during for-of probing; ';' consumed */
    } else if (tok(c, 0).type == TOK_SEMI) {
        adv(c);
    } else if (tok(c, 0).type == TOK_ID && is_decl_keyword(tok(c, 0).id)) {
        parse_declaration(c); /* consumes the ';' it requires */
    } else {
        parse_expression(c);
        emit(c, OP_POP, 0, 0);
        Token semi = adv(c);
        if (semi.type != TOK_SEMI) cerror(semi.pos, "expected ';' in for header");
    }

    /* per-iteration generation boundary (spec: ForBodyEvaluation
     * calls CreatePerIterationEnvironment once per iteration — the
     * init-time environment is not iteration 1's; closures minted in
     * the init freeze at their init-time values) */
    emit(c, OP_CLOSE_SLOTS, preHeader, 0);
    /* condition */
    uint32_t start = c->unit->codeCount;
    if (tok(c, 0).type == TOK_SEMI) {
        adv(c);
    } else {
        parse_expression(c);
        endJump = emit(c, OP_JMP_IF_FALSE, 0, 0);
        haveCond = 1;
        Token semi = adv(c);
        if (semi.type != TOK_SEMI) cerror(semi.pos, "expected ';' in for header");
    }

    /* update: parsed at its textual position, emitted after the body via
     * a scratch unit (splice_unit remaps pool refs and jump targets) */
    Program* scratch = calloc(1, sizeof(Program));
    if (!scratch) m_fatal("out of memory");
    Program* savedUnit = c->unit;
    c->unit = scratch;
    if (tok(c, 0).type != TOK_RPAREN) {
        parse_expression(c);
        emit(c, OP_POP, 0, 0);
    }
    Token rp = adv(c);
    if (rp.type != TOK_RPAREN) cerror(rp.pos, "expected ')' after for header");
    c->unit = savedUnit;

    ctx->contFloor = c->localCount; /* header stays alive across continue */
    ctx->breakFloor = preHeader;
    ctx->closeFloor = preHeader;
    ctx->isSwitch = 0;
    ctx->isBlock = 0;
    ctx->nBreaks = 0;
    ctx->nConts = 0;

    parse_body(c);

    /* continue lands here: close captured cells once (shared by the
     * fall-through path and the continue jumps — the increment env is
     * fresh on every path, spec CreatePerIterationEnvironment before
     * the increment), then the spliced update */
    ctx->start = c->unit->codeCount;
    patch_conts(c, ctx, ctx->start);
    emit(c, OP_CLOSE_SLOTS, preHeader, 0);
    splice_unit(c->unit, scratch);
    emit(c, OP_JMP, start, 0);

    if (haveCond) patch_jump(c, endJump);
    /* close the header scope's captured cells before the pop (a
     * closure minted inside an initializer can capture a header
     * binding) */
    emit(c, OP_CLOSE_SLOTS, preHeader, 0);
    end_scope(c); /* pops header bindings; cond-false flows through it too */
    for (uint32_t i = 0; i < ctx->nBreaks; i++)
        c->unit->code[ctx->breaks[i]].a = c->unit->codeCount;
    c->loopDepth--;
}

/* — switch — */

#define MAX_CASES 256 /* Mikro profile bound; esbuild bundles stay far below it */

typedef struct {
    int isDefault;
    Program* test;  /* scratch unit compiled at the label position */
    Program* body;  /* scratch unit compiled at the label position */
    uint32_t bodyJump; /* main-unit OP_JMP position; patches to body start */
    uint32_t* brkBefore; /* loop-ctx break counts captured just before and
                          * just after this body parses: the delta range is
                          * the records this body added (heap, 64 slots) */
    uint32_t* cntBefore;
    uint32_t* brkAfter;
    uint32_t* cntAfter;
} CaseRec;

/* break/continue jumps recorded while compiling a body scratch unit are
 * scratch-relative; shift the records this body added (the frozen
 * before/after count range) into main-unit coordinates when its scratch
 * is spliced, so the owning loop's patch pass lands correctly */
static void ctx_jump_snapshot(Compiler* c, uint32_t brkIn[64], uint32_t cntIn[64]) {
    for (int i = 0; i < c->loopDepth; i++) {
        brkIn[i] = c->loops[i].nBreaks;
        cntIn[i] = c->loops[i].nConts;
    }
}
static void ctx_jump_remap(Compiler* c, uint32_t brkBefore[64], uint32_t brkAfter[64],
                           uint32_t cntBefore[64], uint32_t cntAfter[64], uint32_t at) {
    for (int i = 0; i < c->loopDepth; i++) {
        for (uint32_t j = brkBefore[i]; j < brkAfter[i]; j++)
            c->loops[i].breaks[j] += at;
        for (uint32_t j = cntBefore[i]; j < cntAfter[i]; j++)
            c->loops[i].conts[j] += at;
    }
}

/*
 * switch (discriminant) { case A: ... default: ... }
 *
 * Spec shape, single pass: the discriminant is evaluated once into a
 * hidden binding; every case expression then compares against it, in
 * source order, before any clause body runs; the first match jumps to
 * its clause, otherwise the default clause (or the end) runs. Clause
 * bodies fall through into each other; `break` is the only way out
 * short of falling off the end. continue does not bind to a switch — it
 * skips past it to the nearest loop (handled in parse_continue).
 *
 * The compare chain must precede all bodies in bytecode, but the source
 * interleaves labels with bodies — so labels and bodies are each parsed
 * at their textual position into scratch units (bindings resolve against
 * the live region), then assembled: [GET d, test, STRICT_EQ, JIF_FALSE
 * next / jmp body]*, jmp default|end, then the bodies spliced in order.
 * break/continue recorded inside scratch bodies gain the splice offset.
 */
static void parse_switch(Compiler* c) {
    Token kw = adv(c); /* 'switch' */
    free(kw.id);
    Token lp = adv(c);
    if (lp.type != TOK_LPAREN) cerror(lp.pos, "expected '(' after 'switch'");
    uint32_t preSwitch = c->localCount;

    if (c->loopDepth >= 64) m_fatal("loop nesting too deep");
    LoopCtx* ctx = &c->loops[c->loopDepth++];
    ctx->start = 0;
    ctx->isSwitch = 1;
    ctx->isBlock = 0;
    ctx->nBreaks = 0;
    ctx->nConts = 0;
    ctx->contFloor = preSwitch; /* no continue targets a switch; break only */
    ctx->breakFloor = preSwitch;
    ctx->closeFloor = preSwitch;
    ctx->seq = c->seqCounter++;
    ctx->iterSlot = -1;
    ctx->iterAsync = 0;

    parse_expression(c); /* discriminant onto the stack */
    Token rp = adv(c);
    if (rp.type != TOK_RPAREN) cerror(rp.pos, "expected ')' after switch discriminant");
    Token lb = adv(c);
    if (lb.type != TOK_LBRACE) cerror(lb.pos, "expected '{' to open switch body");

    /* the clause block is one region: its lets and functions exist before
     * any clause parses (a case body may call a function another case
     * declares — same prescan discipline as a plain block) */
    begin_scope(c);
    /* hidden discriminant: its value is already at the top of the stack;
     * declaring it before the region lets keeps binding slots aligned
     * with the runtime stack (the lets' undefined pushes land above it) */
    declare_binding(c, kw.pos, hidden_name(), 1, 0);
    uint32_t dSlot = c->localCount - 1;
    RegionScan rs = {0};
    Lexer scanLx = c->lx;
    scan_region(&scanLx, 1, &rs);
    if (rs.err) exit(1); /* lexer error already reported */
    region_drop_vars(&rs);
    enter_region(c, &rs);
    free(rs.fns);
    free(rs.lets);


    CaseRec cases[MAX_CASES];
    uint32_t nCases = 0;
    int defaultIdx = -1;

    for (;;) {
        Token t = tok(c, 0);
        if (t.type == TOK_RBRACE) break;
        if (t.type == TOK_EOF) cerror(t.pos, "expected 'case', 'default' or '}'");
        if (t.type == TOK_ERROR) exit(1);
        if (!str_is(t, "case") && !str_is(t, "default"))
            cerror(t.pos, "expected 'case', 'default' or '}' in switch body");
        if (nCases >= MAX_CASES) m_fatal("too many case clauses (profile bound)");
        CaseRec* cr = &cases[nCases];
        cr->isDefault = str_is(t, "default");
        free(adv(c).id);

        if (cr->isDefault) {
            if (defaultIdx >= 0)
                cerror(t.pos, "SyntaxError: more than one 'default' clause");
            defaultIdx = (int)nCases;
            cr->test = NULL;
        } else {
            Program* test = calloc(1, sizeof(Program));
            if (!test) m_fatal("out of memory");
            Program* saved = c->unit;
            c->unit = test;
            parse_expression(c);
            c->unit = saved;
            cr->test = test;
        }
        Token colon = adv(c);
        if (colon.type == TOK_ERROR) exit(1);
        if (colon.type != TOK_COLON)
            cerror(colon.pos, "expected ':' after case clause");

        /* clauses have no braces: statements until the next label. break and
         * continue inside record scratch-relative positions — freeze the
         * per-ctx count range now; the splice shifts exactly these records
         * (later bodies' records must not be shifted by earlier splices) */
        uint32_t* brkBefore = malloc(sizeof(uint32_t) * 64);
        uint32_t* cntBefore = malloc(sizeof(uint32_t) * 64);
        uint32_t* brkAfter = malloc(sizeof(uint32_t) * 64);
        uint32_t* cntAfter = malloc(sizeof(uint32_t) * 64);
        if (!brkBefore || !cntBefore || !brkAfter || !cntAfter)
            m_fatal("out of memory");
        ctx_jump_snapshot(c, brkBefore, cntBefore);

        Program* body = calloc(1, sizeof(Program));
        if (!body) m_fatal("out of memory");
        Program* saved = c->unit;
        c->unit = body;
        while (!str_is(tok(c, 0), "case") && !str_is(tok(c, 0), "default") &&
               tok(c, 0).type != TOK_RBRACE && tok(c, 0).type != TOK_EOF)
            parse_statement(c);
        c->unit = saved;
        ctx_jump_snapshot(c, brkAfter, cntAfter);
        cr->body = body;
        cr->brkBefore = brkBefore;
        cr->cntBefore = cntBefore;
        cr->brkAfter = brkAfter;
        cr->cntAfter = cntAfter;
        nCases++;
    }
    Token rb = adv(c); /* '}' */
    if (rb.type != TOK_RBRACE) cerror(rb.pos, "expected '}' to close switch body");

    /* compare chain: every test runs in source order before any body */
    uint32_t pendingFalse = 0;
    for (uint32_t i = 0; i < nCases; i++) {
        if (cases[i].isDefault) continue;
        if (pendingFalse) patch_jump(c, pendingFalse); /* next test starts here */
        emit(c, OP_GET_LOCAL, dSlot, 0);
        splice_unit(c->unit, cases[i].test);
        emit(c, OP_STRICT_EQ, 0, 0);
        pendingFalse = emit(c, OP_JMP_IF_FALSE, 0, 0);
        cases[i].bodyJump = emit(c, OP_JMP, 0, 0);
    }
    if (pendingFalse) patch_jump(c, pendingFalse); /* tests exhausted */
    uint32_t chainJump = emit(c, OP_JMP, 0, 0); /* default clause or end */

    /* bodies splice in source order; fall-through is just adjacency */
    uint32_t defaultBodyStart = 0;
    for (uint32_t i = 0; i < nCases; i++) {
        uint32_t at = c->unit->codeCount;
        if (cases[i].isDefault) defaultBodyStart = at;
        else c->unit->code[cases[i].bodyJump].a = at;
        splice_unit(c->unit, cases[i].body);
        /* shift break/continue records gathered by this body into main
         * coordinates, so the owning loop patches them correctly */
        ctx_jump_remap(c, cases[i].brkBefore, cases[i].brkAfter,
                       cases[i].cntBefore, cases[i].cntAfter, at);
        free(cases[i].brkBefore);
        free(cases[i].cntBefore);
        free(cases[i].brkAfter);
        free(cases[i].cntAfter);
    }

    /* close any cells captured over the clause-region bindings, then pop.
     * The no-default no-match path must land on this tail (the discriminant
     * slot is still live, so the pop belongs to it); break paths unwind at
     * their own jump site and exit after the pop. */
    uint32_t tailPos = c->unit->codeCount;
    emit(c, OP_CLOSE_SLOTS, c->scope->entry, 0);
    end_scope(c);

    if (defaultIdx >= 0) c->unit->code[chainJump].a = defaultBodyStart;
    else c->unit->code[chainJump].a = tailPos; /* run the close + pop */
    for (uint32_t i = 0; i < ctx->nBreaks; i++)
        c->unit->code[ctx->breaks[i]].a = c->unit->codeCount;
    c->loopDepth--;
}

/* emit a call to hidden finally-wrapper #idx: `this.finallyFn()` so the
 * wrapper sees the enclosing `this` (spec: finally runs with the current
 * this). The call's result is discarded. */
static void emit_finally_call(Compiler* c, uint32_t finIdx) {
    emit(c, OP_GET_THIS, 0, 0);
    if (c->nUpvaluePatches >= 128) m_fatal("too many finally call sites (profile bound)");
    uint32_t at =
        emit(c, OP_CLOSURE, finIdx, 0xFFFFFFFFu); /* b patched post-compile */
    c->upvaluePatchFns[c->nUpvaluePatches] = finIdx;
    c->upvaluePatchAt[c->nUpvaluePatches] = at;
    c->nUpvaluePatches++;
    emit(c, OP_INVOKE, 0, 0);
    /* in an async function the completion (return,
     * throw, the stored abrupt exit) waits for the finally's own
     * awaits, exactly node's semantics — `try { return x } finally
     * { await r }` resolves (or rejects, if the awaited promise does)
     * only after the finally completes. A sync wrapper returns
     * undefined and OP_AWAIT passes it straight through: no deferral,
     * no promise, the sync-era behavior for await-free finallys. */
    if (c->isAsync) emit(c, OP_AWAIT, 0, 0);
    emit(c, OP_POP, 0, 0);
    /* Do not close the frame's open cells here. The old OP_CLOSE_SLOTS 0
     * detached every cell of the current frame "because slots were about
     * to be recycled" — but locals are index-stable for the frame's life
     * and frame teardown (OP_RETURN et al.) closes them anyway. Detaching
     * only desynchronized callers that hold the closures: this frame's own
     * slot reads stayed frozen at the detach moment while the detached
     * cells kept accepting writes (mikro printed stale 0 where node prints
     * 1; remainder probe — module top-level throw-through-finally). */
}

/* run all enclosing finally wrappers, innermost first (spec order). The
 * abrupt value (if any) sits on the stack undisturbed: wrapper bodies are
 * stack-balanced and their result is popped here. */
static void parse_return(Compiler* c) {
    Token kw = adv(c); /* 'return' */
    free(kw.id);
    if (!c->isFunction)
        cerror(kw.pos, "SyntaxError: 'return' outside of function");
    if (c->inFinallyWrapper)
        cerror(kw.pos, "SyntaxError: 'return' inside finally is not in "
                       "the Mikro profile");

    if (tok(c, 0).type == TOK_SEMI || tok(c, 0).nlb) {
        if (tok(c, 0).type == TOK_SEMI) adv(c);
        emit_abrupt_unwind(c, UINT32_MAX);
        if (c->isCtor) {
            emit(c, OP_RETURN_THIS, 0, 0); /* bare return: the instance */
            return;
        }
        emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
        emit(c, OP_RETURN, 0, 0);
        return;
    }
    if (tok(c, 0).type == TOK_RBRACE) {
        emit_abrupt_unwind(c, UINT32_MAX);
        if (c->isCtor) {
            emit(c, OP_RETURN_THIS, 0, 0);
            return;
        }
        emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
        emit(c, OP_RETURN, 0, 0);
        return;
    }
    parse_expression(c);
    stmt_semi(c);
    if (c->isAsync && c->isGenerator)
        emit(c, OP_AWAIT, 0, 0); /* 13.10.1 ReturnStatement: if
                                    GetGeneratorKind() is async, the
                                    operand value is Await(ed) before
                                    the return completion  —
                                    a thenable getter fires here     */
    emit_abrupt_unwind(c, UINT32_MAX); /* value already on the stack */
    if (c->isCtor) {
        /* constructor: an explicit object wins per spec, else instance */
        emit(c, OP_CTOR_RETURN, 0, 0);
        return;
    }
    emit(c, OP_RETURN, 0, 0);
}

/* textual function declarations were instantiated at scope entry; here we
 * only consume their tokens */
static void skip_function_decl(Compiler* c) {
    Token t0 = tok(c, 0);
    if (str_is(t0, "async"))
        adv(c); /* 'async' */
    adv(c);                    /* 'function' */
    if (tok(c, 0).type == TOK_STAR)
        adv(c); /* '*' — the hoisted compile owns the annotation  */
    Token nm = adv(c);
    if (nm.type != TOK_ID) cerror(nm.pos, "SyntaxError: expected function name");
    if (is_reserved(nm.id))
        cerror(nm.pos, "SyntaxError: '%s' is reserved", nm.id);
    free(nm.id);
    Token lp = adv(c);
    if (lp.type != TOK_LPAREN) cerror(lp.pos, "expected '(' after function name");
    skip_parens(c);
    Token lb = adv(c);
    if (lb.type != TOK_LBRACE) cerror(lb.pos, "expected '{' in function body");
    skip_braces(c);
    c->lx.afterBlock = 1; /* statement position: a '/' now opens a regex
                             (function declarations close in statement
                             position) */
}

/*
 * Parse (and validate) an export declaration. Exports are a link-time
 * artifact — this runtime is the final consumer, so there is nothing to
 * link; the statement is a no-op beyond validating that every exported
 * name refers to a declared binding (per the ESM link-time rule) and that
 * no unsupported export form sneaked in (default / namespace / export-
 * declarations — none are measured; all are hard errors).
 */
static void parse_export_statement(Compiler* c) {
    adv(c); /* 'export' */
    Token t = tok(c, 0);

    if (t.type == TOK_ID && str_is(t, "default"))
        cerror(t.pos, "SyntaxError: default exports are not in the Mikro profile");
    if (t.type == TOK_STAR)
        cerror(t.pos, "SyntaxError: 'export *' is not in the Mikro profile");
    if (t.type == TOK_ID &&
        (is_decl_keyword(t.id) || str_is(t, "function") || str_is(t, "class") ||
         str_is(t, "async")))
        cerror(t.pos,
               "SyntaxError: export declarations are not in the Mikro profile "
               "(use 'export { … }')");

    Token lb = adv(c);
    if (lb.type != TOK_LBRACE)
        cerror(lb.pos, "expected '{' after 'export'");
    if (tok(c, 0).type == TOK_RBRACE) {
        adv(c); /* export {}; */
    } else {
        for (;;) {
            Token n = tok(c, 0);
            if (n.type != TOK_ID)
                cerror(n.pos, "expected an export name");
            adv(c);
            const char* local = n.id;
            int localOwned = 0;
            if (str_is(tok(c, 0), "as")) {
                adv(c);
                Token al = adv(c);
                if (al.type != TOK_ID)
                    cerror(al.pos, "expected an alias after 'as'");
                /* the local name (n.id) is what must resolve */
            }
            /* link-time check: the exported (local) name must be declared */
            if (!find_binding(c, local) && host_global_index(local) < 0)
                cerror(n.pos, "SyntaxError: export name '%.*s' is not declared",
                       (int)strlen(local), local);
            (void)localOwned;
            Token sep = adv(c);
            if (sep.type == TOK_COMMA) continue;
            if (sep.type == TOK_RBRACE) break;
            cerror(sep.pos, "expected ',' or '}' in the export list");
        }
    }
    stmt_semi(c);
}

/*
 * Parse (and validate) an import declaration. Binding initialization was
 * already emitted at region entry (ESM hoisting) — this pass only checks
 * the grammar and the specifier, then consumes the trailing semicolon.
 */
static void parse_import_statement(Compiler* c) {
    adv(c); /* 'import' */
    Token t = tok(c, 0);

    if (t.type == TOK_STRING) {
        adv(c); /* the specifier */
        char* specC = m_str_utf8dup(t.str);
        int known = m_module_index_n(specC, strlen(specC)) >= 0;
        free(specC);
        char* spc1 = m_str_utf8dup(t.str);
        if (!known)
            cerror(t.pos,
                   "SyntaxError: '%s' is not a builtin module (slice: "
                   "node:fs, node:fs/promises, node:path, node:crypto, "
                   "node:url, node:os, node:buffer, node:events, node:net, node:http, "
                   "node:https, node:http2, node:tls, node:child_process, "
                   "node:dns, node:dns/promises)",
                   spc1);
        free(spc1);
        stmt_semi(c);
        return;
    }
    if (t.type == TOK_STAR) {
        /* `import * as ns from "node:x"`
         * — the region scan records the namespace-object binding (the
         * same object the default form binds; the bundles esbuild
         * emits for external builtins carry the shape) */
        adv(c); /* '*' */
        if (!str_is(tok(c, 0), "as"))
            cerror(tok(c, 0).pos, "SyntaxError: expected 'as' after '*' "
                                  "in the namespace import");
        adv(c);
        Token nid = adv(c);
        if (nid.type != TOK_ID || is_reserved(nid.id))
            cerror(nid.pos, "SyntaxError: invalid namespace import name");
        if (!str_is(tok(c, 0), "from"))
            cerror(tok(c, 0).pos, "SyntaxError: expected 'from' in the "
                                  "import declaration");
        adv(c);
        Token sp = adv(c);
        if (sp.type != TOK_STRING)
            cerror(sp.pos,
                   "expected the module specifier (a builtin 'node:*' module)");
        char* specN = m_str_utf8dup(sp.str);
        if (m_module_index_n(specN, strlen(specN)) < 0) {
            cerror(sp.pos,
                   "SyntaxError: '%s' is not a builtin module (slice: "
                   "node:fs, node:fs/promises, node:path, node:crypto, "
                   "node:url, node:os, node:buffer, node:events, node:net, "
                   "node:http, node:https, node:http2, node:tls, "
                   "node:child_process, node:dns, node:dns/promises)",
                   specN);
        }
        free(specN);
        stmt_semi(c);
        return;
    }
    /* a default-import local name is an ordinary binding identifier —
     * `import as from "..."` (and `import from from ...`, `import
     * satisfies from ...`) is legal JS that esbuild emits under identifier
     * minification; only the reserved set may be excluded, never
     * contextual keywords */
    if (t.type == TOK_ID && !is_reserved(t.id)) {
        /* default import: `import Local from "..."` (or `import Local, { ... }
         * from "..."`). Valid for builtin modules: Local binds the module
         * namespace object (the CJS-interop shape esbuild emits) */
        adv(c);
        Token after = tok(c, 0);
        if (after.type == TOK_COMMA) adv(c); /* the named list follows */
        else if (!str_is(after, "from"))
            cerror(after.pos, "expected ',' or 'from' after the default import");
    }
    if (tok(c, 0).type == TOK_LBRACE) {
        Token lb = adv(c);
        if (lb.type != TOK_LBRACE)
            cerror(lb.pos, "expected '{' in the import declaration");
    for (;;) {
        Token n = tok(c, 0);
        if (n.type == TOK_RBRACE) { adv(c); break; }
        if (n.type != TOK_ID)
            cerror(n.pos, "expected an import name");
        adv(c);
        if (str_is(tok(c, 0), "as")) {
            adv(c);
            Token al = adv(c);
            if (al.type != TOK_ID)
                cerror(al.pos, "expected an alias after 'as'");
        }
        Token sep = adv(c);
        if (sep.type == TOK_COMMA) continue;
        if (sep.type == TOK_RBRACE) break;
        cerror(sep.pos, "expected ',' or '}' in the import list");
    }
    } else if (!str_is(tok(c, 0), "from")) {
        cerror(tok(c, 0).pos, "expected '{' or 'from' in the import declaration");
    }
    Token from = adv(c);
    if (from.type != TOK_ID || !str_is(from, "from"))
        cerror(from.pos, "expected 'from' after the import list");
    Token sp = adv(c);
    if (sp.type != TOK_STRING)
        cerror(sp.pos,
               "expected the module specifier (a builtin 'node:*' module)");
    char* specD = m_str_utf8dup(sp.str);
    if (m_module_index_n(specD, strlen(specD)) < 0) {
        cerror(sp.pos,
               "SyntaxError: '%s' is not a builtin module (slice: "
               "node:fs, node:fs/promises, node:path, node:crypto, "
               "node:url, node:os, node:buffer, node:events, node:net, node:http, "
               "node:https, node:http2, node:tls, node:child_process, "
               "node:dns, node:dns/promises)",
               specD);
    }
    free(specD);
    stmt_semi(c);
}

/* `ident :` statement prefix — label registration + the labeled
 * statement. Loop labels pin their target by loopDepth; a labelled block
 * pushes a break-only context of its own; anything else is bound but
 * not a break target. Labels are function-scoped: a nested function
 * body is a fresh Compiler, so entries never leak across. */
static void parse_label_statement(Compiler* c) {
    Token name = adv(c);
    free(adv(c).id); /* ':' */
    for (int i = 0; i < c->lcount; i++)
        if (strcmp(c->labels[i].name, name.id) == 0)
            cerror(name.pos, "SyntaxError: duplicate label '%s'", name.id);
    if (str_is(name, "function") || str_is(name, "class"))
        cerror(name.pos,
               "SyntaxError: '%s' declarations cannot be labeled "
               "(strict mode)", name.id);
    if (c->lcount >= 128) m_fatal("too many labels in one function");
    c->labels[c->lcount].name = xstrdup(name.id);
    c->labels[c->lcount].depthBase = c->loopDepth;
    c->labels[c->lcount].breakable = 0;
    int li = c->lcount++;
    free(name.id);

    Token nx = tok(c, 0);
    if (nx.type == TOK_LBRACE) {
        /* labelled block: a break-only context (the switch shape) */
        if (c->loopDepth >= 64) m_fatal("loop nesting too deep");
        LoopCtx* ctx = &c->loops[c->loopDepth++];
        ctx->start = 0;
        ctx->isSwitch = 1; /* break binds; continue skips past */
        ctx->isBlock = 1;  /* ...but unlabeled break may not bind */
        ctx->nBreaks = 0;
        ctx->nConts = 0;
        ctx->contFloor = c->localCount;
        ctx->breakFloor = c->localCount;
        ctx->closeFloor = c->localCount;
        ctx->seq = c->seqCounter++;
        ctx->iterSlot = -1;
        ctx->iterAsync = 0;
        c->labels[li].breakable = 1;
        parse_block(c);
        for (uint32_t i = 0; i < ctx->nBreaks; i++)
            c->unit->code[ctx->breaks[i]].a = c->unit->codeCount;
        c->loopDepth--;
    } else {
        /* for/while/do: their own ctx lands exactly at depthBase. All
         * stacked labels on this target (nested: deep: while ...) own
         * it together; anything else: bound, but `break L` from inside
         * it is an error resolved at the break site. */
        if (nx.type == TOK_ID && (str_is(nx, "for") || str_is(nx, "while") ||
                                  str_is(nx, "do"))) {
            c->labels[li].breakable = 1;
            for (int i = li - 1; i >= 0; i--)
                if (c->labels[i].depthBase == c->labels[li].depthBase)
                    c->labels[i].breakable = 1;
        }
        parse_statement(c);
    }
    c->lcount--;
}

#define STMT_DEPTH_MAX 1024 /* blocks and if/while bodies count double
                               (parse_statement -> parse_block -> loop) */
void parse_statement_inner(Compiler* c);
void parse_statement(Compiler* c) {
    if (++c->stmtDepth > STMT_DEPTH_MAX)
        cerror(tok(c, 0).pos, "SyntaxError: statement nesting too deep "
                              "(profile bound)");
    parse_statement_inner(c);
    c->stmtDepth--;
}
void parse_statement_inner(Compiler* c) {
    Token t = tok(c, 0);

    if (t.type == TOK_LBRACE) {
        parse_block(c);
        return;
    }
    if (t.type == TOK_SEMI) {
        adv(c);
        return;
    }
    if (t.type == TOK_ID) {
        /* `import(...)` — the literal-builtin dynamic import is
         * an expression (a call, legal anywhere per spec), never an
         * import declaration: excluded from the declaration arm so it
         * falls to the expression path */
        if (str_is(t, "import") && tok(c, 1).type != TOK_DOT &&
            tok(c, 1).type != TOK_LPAREN) {
            if (c->isFunction)
                cerror(t.pos,
                       "SyntaxError: import declarations are only allowed "
                       "in the module's top-level region");
            parse_import_statement(c);
            return;
        }
        if (str_is(t, "export")) {
            if (c->isFunction)
                cerror(t.pos,
                       "SyntaxError: export declarations are only allowed "
                       "in the module's top-level region");
            parse_export_statement(c);
            return;
        }
        if (is_decl_keyword(t.id)) {
            parse_declaration(c);
            return;
        }
        if (str_is(t, "function")) {
            skip_function_decl(c);
            return;
        }
        if (str_is(t, "async") && !tok(c, 1).nlb &&
            str_is(tok(c, 1), "function")) {
            skip_function_decl(c);
            return;
        }
        if (str_is(t, "if")) {
            parse_if(c);
            return;
        }
        if (str_is(t, "while")) {
            parse_while(c);
            return;
        }
        if (str_is(t, "do")) {
            parse_do(c);
            return;
        }
        if (str_is(t, "switch")) {
            parse_switch(c);
            return;
        }
        if (str_is(t, "class")) {
            adv(c); /* parse_class expects 'class' consumed (primary path
                      * already consumes it via parse_primary) */
            parse_class(c, 1, t.pos); /* binding prescanned by the scanner */
            return;
        }
        if (str_is(t, "try")) {
            parse_try(c);
            return;
        }
        if (str_is(t, "throw")) {
            parse_throw(c);
            return;
        }
        if (str_is(t, "for")) {
            parse_for(c);
            return;
        }
        if (str_is(t, "break")) {
            parse_break(c);
            return;
        }
        if (str_is(t, "continue")) {
            parse_continue(c);
            return;
        }
        if (str_is(t, "return")) {
            parse_return(c);
            return;
        }
        if (str_is(t, "debugger")) {
            /* mikro has no debugger host hook — the statement is a
             * spec no-op (node with no debugger attached behaves
             * identically); the word stays reserved as a binding */
            adv(c);
            if (tok(c, 0).type == TOK_SEMI) adv(c);
            else if (tok(c, 0).type != TOK_RBRACE && tok(c, 0).type != TOK_EOF &&
                     !tok(c, 0).nlb)
                cerror(t.pos, "SyntaxError: expected ';' after debugger statement");
            return;
        }
        if (str_is(t, "else")) cerror(t.pos, "SyntaxError: unexpected 'else'");

        /* statement label: `ident :` (after the keyword chain, so
         * keywords can never be labels) */
        if (tok(c, 1).type == TOK_COLON) {
            parse_label_statement(c);
            return;
        }
    }

    /* expression statement — its ';' ends the statement, ASI may
     * insert one at a line break (nothing else may separate two
     * same-line statements) */
    parse_expression(c);
    Token after = tok(c, 0);
    if (after.type == TOK_SEMI) { adv(c); }
    else if (after.type != TOK_RBRACE && after.type != TOK_EOF && !after.nlb)
        cerror(after.pos, "SyntaxError: expected ';' — a statement ends "
                          "at ';' or a line break (ASI)");
    emit(c, OP_POP, 0, 0);
}

/*
 * — emitted fusions —
 *
 * A post-pass over every finalized unit, not an emit-time peephole: a
 * label boundary records `u->codeCount` (loop starts, catch entries,
 * splice sites) and the next emitted instruction would happily merge
 * backward across it — an emit-time fusion silently skips that
 * instruction on every backward jump. Here, compilation is finished,
 * every jump target sits in an operand, so the pairs can be cut under
 * one guard: an instruction may fuse with its successor only when
 * nothing anywhere lands on the successor (landing on the first
 * member runs the fused pair — exactly what the original two did
 * from that address).
 *
 * Partner set constraint: no target-carrying opcode (jmp family,
 * PUSH_HANDLER) and no closure (its operand-b is patched after
 * emission) is ever a partner, so a fusion can never orphan a fixup.
 * The pairs are the hot-path histogram the PikoDB deferred-write
 * profile named; each removes one fetch+dispatch on a walk where the
 * tier was measured at 10x node on validation alone.
 */
static void peephole_unit(Program* u) {
    uint32_t n = u->codeCount;
    if (n < 2) return;

    uint8_t* isTarget = calloc((size_t)n + 1, 1);
    uint32_t* map = malloc(sizeof(uint32_t) * ((size_t)n + 1));
    Instr* out = malloc(sizeof(Instr) * n);
    if (!isTarget || !map || !out) m_fatal("out of memory");
    for (uint32_t i = 0; i < n; i++) {
        Instr in = u->code[i];
        if (in.op == OP_JMP || in.op == OP_JMP_IF_FALSE ||
            in.op == OP_JMP_IF_TRUE || in.op == OP_JMP_IF_DONE ||
            in.op == OP_PUSH_HANDLER || in.op == OP_ITER_PEEK ||
            in.op == OP_YIELD ||
            in.op == OP_YIELD_STAR)
            /* / : target-carrying like the jmp family —
             * the fuser must guard and renumber their exits; a yield
             * carries two pc operands (a = the resume point, b = the
             * return-completion thunk) and a fusion landing on either
             * strand would strand the generator's state machine */
            isTarget[in.a] = 1; /* one-past-end targets map to slot n */
        if (in.op == OP_YIELD || in.op == OP_YIELD_STAR)
            isTarget[in.b] = 1; /* the return thunk is an entry point    */
        if (in.op == OP_FORIN_HAS)
            isTarget[in.b] = 1; /* the live-deletion skip target        */
    }

    uint32_t j = 0;
    for (uint32_t i = 0; i < n; ) {
        if (i + 1 < n && !isTarget[i + 1]) {
            Instr a = u->code[i], b = u->code[i + 1];
            Instr f = a;
            int fused = 1;
            switch (a.op) {
                case OP_CONST:
                    if (b.op == OP_CONST) f = (Instr){OP_PUSH_CONST_CONST, a.a, b.a};
                    else if (b.op == OP_RETURN) f = (Instr){OP_CONST_RETURN, a.a, 0};
                    else if (b.op == OP_GET_LOCAL) f = (Instr){OP_PUSH_CONST_LOCAL, a.a, b.a};
                    else fused = 0;
                    break;
                case OP_GET_LOCAL:
                    if (b.op == OP_CONST) f = (Instr){OP_PUSH_LOCAL_CONST, a.a, b.a};
                    else fused = 0;
                    break;
                case OP_POP:
                    if (b.op == OP_GET_LOCAL) f = (Instr){OP_POP_GET_LOCAL, b.a, 0};
                    else fused = 0;
                    break;
                case OP_SET_LOCAL:
                    if (b.op == OP_POP) f = (Instr){OP_STORE_LOCAL, a.a, 0};
                    else fused = 0;
                    break;
                case OP_GET_THIS:
                    if (b.op == OP_DUP) f = (Instr){OP_THIS_DUP, 0, 0};
                    else fused = 0;
                    break;
                case OP_DUP:
                    if (b.op == OP_GET_PROP) f = (Instr){OP_DUP_GET_PROP, b.a, 0};
                    else fused = 0;
                    break;
                case OP_GET_PROP:
                    if (b.op == OP_GET_LOCAL) f = (Instr){OP_GET_PROP_LOCAL, a.a, b.a};
                    else fused = 0;
                    break;
                default:
                    fused = 0;
            }
            if (fused) {
                map[i] = j;
                map[i + 1] = j; /* untargeted: nobody needs its slot */
                out[j++] = f;
                i += 2;
                continue;
            }
        }
        map[i] = j;
        out[j++] = u->code[i];
        i++;
    }
    map[n] = j;

    /* operands that name code renumber through the map; pool and slot
     * operands are untouched (the pool never renumbers after compile) */
    for (uint32_t k = 0; k < j; k++) {
        Instr* in = &out[k];
        switch (in->op) {
            case OP_JMP:
            case OP_JMP_IF_FALSE:
            case OP_JMP_IF_TRUE:
            case OP_JMP_IF_DONE:
            case OP_PUSH_HANDLER:
            case OP_ITER_PEEK:
                in->a = map[in->a];
                break;
            case OP_YIELD:
            case OP_YIELD_STAR:
                /* both pc operands renumber through the map */
                in->a = map[in->a];
                in->b = map[in->b];
                break;
            case OP_FORIN_HAS:
                in->b = map[in->b];
                break;
            default:
                break;
        }
    }

    free(isTarget);
    free(map);
    free(u->code);
    u->code = out;
    u->codeCount = j;
}

/* — the zero-argument CreateDynamicFunction mint: not the eval
 * family — no source text is ever evaluated.
 *
 * `%GeneratorFunction%` / `%AsyncGeneratorFunction%` / `%AsyncFunction%`
 * called with no arguments spec-compile an empty body: no parameters,
 * no statements. Each root program carries three synthetic FnDefs
 * (top-level, `"anonymous"`, empty body, real generator/async code) so
 * the ordinary closure machinery — dispatch, the generator-family
 * [[GetPrototypeOf]] faces, the per-fn `.prototype` own mint, the
 * OP_NEW refusal (isGenerator) — all applies unchanged. The family
 * constructor natives (kFnStratumNatives, host.c) mint fresh
 * closures from them via m_family_mint when argc == 0; any argument
 * keeps the loud eval-family refusal.
 *
 * Spans are synthetic-source-relative, meaningless to the root module,
 * so they are zeroed; the mint sets the MFn's toString span to the
 * exact bytes node prints for the mint. */
static int sInMintAppend = 0;
static void prog_append_family_mints(Program* prog) {
    if (sInMintAppend) return; /* the synthetic compile re-enters */
    sInMintAppend = 1;
    static const char kSynth[] =
        "function* anonymous(){}\n"
        "async function* anonymous(){}\n"
        "async function anonymous(){}\n";
    Program* syn = compile_program(kSynth, sizeof kSynth - 1);
    if (!syn) m_fatal("internal: family mint synthesis failed");
    if (syn->functionsCount != 3)
        m_fatal("internal: family mint synthesis arity");
    for (uint32_t i = 0; i < syn->functionsCount; i++) {
        prog->functions = realloc(prog->functions,
            sizeof(FnDef) * (size_t)(prog->functionsCount + 1));
        if (!prog->functions) m_fatal("out of memory");
        FnDef* dst = &prog->functions[prog->functionsCount];
        dst[0] = syn->functions[i];
        dst->spanStart = 0;
        dst->spanEnd = 0;
        dst->nUp = 0;
        dst->up = NULL;
        prog->functionsCount++;
    }
    prog->familyMintGen = prog->functionsCount - 3;
    prog->familyMintAsyncGen = prog->functionsCount - 2;
    prog->familyMintAsync = prog->functionsCount - 1;
    /* the synthetic program's code/pool are never freed — the
     * family-mint FnDefs copied above reference them, and the GC roots
     * walk (roots_program_tree) recurses into them at every collection.
     * One-shot process; the leak is permanent by design (as latent a
     * bug as this is for — the walk touched freed memory from
     * day one). */
    (void)syn;
    sInMintAppend = 0;
}

Program* compile_program(const char* src, size_t len) {
    Compiler c = {0}; c.selfSlot = 0xFFFFFFFFu; c.paramTdzFloor = 0xFFFFFFFFu;
    c.homeInstSlot = -1;
    c.homeClsSlot = -1;
    Program* prog = calloc(1, sizeof(Program));
    if (!prog) m_fatal("out of memory");
    prog->familyMintGen = 0xFFFFFFFFu;
    prog->familyMintAsyncGen = 0xFFFFFFFFu;
    prog->familyMintAsync = 0xFFFFFFFFu;
    /* the root borrows the module source (the one-shot process keeps it
     * alive); every function span and the fn-toString native slice
     * through it. Nested units keep src=null */
    prog->src = src;
    prog->srcLen = len;
    c.prog = prog;
    c.unit = prog;
    lex_init(&c.lx, src, len);

    /* top-level region: every declaration exists before any statement —
     * the JavaScript lexical model, and what makes hoisting sound */
    RegionScan rs = {0};
    Lexer scanLx = c.lx;
    scan_region(&scanLx, 0, &rs);
    if (rs.err) return NULL; /* lexer error already reported */
    enter_region(&c, &rs);
    free(rs.fns);
    free(rs.lets);
    reserve_home_locals(&c, 0); /*  homes for the root unit */
    for (uint32_t i = 0; i < rs.importCount; i++) {
        free(rs.imports[i].imported);
        if (rs.imports[i].local != rs.imports[i].imported)
            free(rs.imports[i].local);
    }
    free(rs.imports);

    for (;;) {
        Token t = tok(&c, 0);
        if (t.type == TOK_EOF) break;
        if (t.type == TOK_ERROR) return NULL;
        parse_statement(&c);
    }

    emit(&c, OP_HALT, 0, 0);

    /* fusions: after the last patch (halt), over every unit —
     * the top level and each function's own (the fn table is flat on
     * the root Program, so one walk sees them all) */
    peephole_unit(prog);
    for (uint32_t i = 0; i < prog->functionsCount; i++)
        peephole_unit(prog->functions[i].code);

    prog_append_family_mints(prog);

    return prog;
}
