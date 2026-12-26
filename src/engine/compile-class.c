/*
 * compile-class.c — the classes tier.
 *
 * The class grammar: fields (public and private, static and instance),
 * the constructor synthesis (base and derived), the static-elements
 * interleave, accessors, computed member names. See compile-internal.h
 * for the shared implementation face. The corpus byte-diff pins
 * behavior.
 */
#include "compile-internal.h"
#include "lex.h"

/* — classes —
 *
 * class Name { constructor() {} m(a) {} static s() {} field = init }
 *
 * Compiles to a constructor function (the class's value) plus one shared
 * methods object that becomes every instance's `proto` (one-level at
 * first; the walk in the VM handles chains for `extends` later). Fields
 * parse before the constructor is compiled, so they emit as a prelude —
 * `this.field = init` — inside the constructor unit, via the recorded
 * init offsets (the same re-lex technique as pattern defaults).
 */


/*
 * Instance field initialization: the prelude of a base-class constructor,
 * and the block emitted right after each super() call in a derived one
 * (spec: instance elements initialize immediately after the super
 * constructor completes). Assignment semantics (documented deviation),
 * fields fire in declaration order.
 */
/* one public instance field: `this.<name> = <init|undefined>` */
static void emit_public_field(Compiler* f, const ClassField* field) {
    emit(f, OP_GET_THIS, 0, 0);
    if (field->defaultPos) {
        /* the initializer body lives in the field-init universe:
         * `arguments` is banned (the spec's early error) even
         * though the surrounding constructor has its own */
        int saved = f->inFieldInit;
        f->inFieldInit = 1;
        compile_default_expr(f, field->defaultPos);
        emit_infer_fn_name_top(f, field->defaultPos, field->name, UINT32_MAX);
        f->inFieldInit = saved;
    } else {
        emit(f, OP_CONST, pool_add(f, M_UNDEFINED), 0);
    }
    /* [[DefineOwnProperty]], not assignment: a same-named proto
     * accessor must never intercept (node-probed with the
     * descriptor tier live) */
    emit(f, OP_INIT_FIELD,
         pool_add(f, m_ptr_value(m_string_new(field->name,
                                              (uint32_t)strlen(field->name)))), 0);
    emit(f, OP_POP, 0, 0);
}

/* one private instance field slot: declared-before-read enforced at
 * the OP_GET_PRIV_FIELD site; here we just add it (spec
 * PrivateFieldAdd, in source order with the public fields) */
static void emit_private_field(Compiler* f, const PrivMember* pm) {
    uint32_t who = pool_add(f,
        m_ptr_value(m_string_new(pm->name, (uint32_t)strlen(pm->name))));
    emit(f, OP_GET_THIS, 0, 0);
    if (pm->defaultPos) {
        int saved = f->inFieldInit;
        f->inFieldInit = 1;
        compile_default_expr(f, pm->defaultPos);
        emit_infer_fn_name_top(f, pm->defaultPos, pm->name, UINT32_MAX);
        f->inFieldInit = saved;
    } else {
        emit(f, OP_CONST, pool_add(f, M_UNDEFINED), 0);
    }
    emit(f, OP_INIT_PRIV_FIELD, pm->id, who);
    emit(f, OP_POP, 0, 0);
}

/* — instance field initialization, merged into one source-order
 * stream of public and private fields (spec: PrivateFieldAdd is
 * declaration-ordered against the public fields, not hoisted ahead of
 * them — `class C { y = this.#x; #x; }` must throw a TypeError). */
void emit_field_prelude(Compiler* f, ClassField* fields,
                               uint32_t nFields,
                               const PrivMember* privs, uint32_t nPrivs) {
    uint32_t i = 0, j = 0;
    while (1) {
        while (i < nFields && fields[i].isStatic) i++;
        while (j < nPrivs &&
               (privs[j].isStatic || privs[j].fnIdx != UINT32_MAX)) j++;
        if (i >= nFields && j >= nPrivs) break;
        int takePublic;
        if (i >= nFields) takePublic = 0;
        else if (j >= nPrivs) takePublic = 1;
        else takePublic = fields[i].keyPos <= privs[j].keyPos;
        if (takePublic) {
            emit_public_field(f, &fields[i]);
            i++;
        } else {
            emit_private_field(f, &privs[j]);
            j++;
        }
    }
}

/*
 * The private-element prelude: private methods & accessors install
 * as hidden slots on the instance first (declaration order) — every
 * private element exists before any field initializer runs (spec), so a
 * field initializer may call this.#m(). Private fields initialize in
 * declaration order, mirroring the public prelude. Runs with the public
 * field prelude at the same two anchor points (base ctor entry, or each
 * super() return for derived) — the spec's InitializeInstanceElements.
 */
void emit_private_prelude(Compiler* f, const PrivMember* privs,
                                 uint32_t n) {
    uint32_t privFnIdx = 0; /* the mint-order index, shared with the
                             * OP_SET_CLASS_PRIV emission at class creation */
    for (uint32_t i = 0; i < n; i++) {
        const PrivMember* pm = &privs[i];
        if (pm->isStatic) continue; /* installed at class creation */
        if (pm->fnIdx == UINT32_MAX) continue; /* fields:   */
        emit(f, OP_GET_THIS, 0, 0);
        emit(f, OP_INIT_PRIV_FN, privFnIdx, (uint32_t)pm->kind);
        privFnIdx++;
    }
}

/*
 * A constructor's own compile: like FK_METHOD, but region lets come
 * alive before the field prelude, and the fall-off return is the fresh
 * instance. Explicit `return expr` ignores non-object exprs per spec
 * (OP_CTOR_RETURN). Derived constructors (isDerived) run no prelude up
 * front — their instance fields initialize right after super() returns.
 */
static uint32_t compile_class_ctor(Compiler* parent, size_t pos,
                                   const char* debugName,
                                   ClassField* fields, uint32_t nFields,
                                   PrivMember* privMembers, uint32_t nPrivMembers,
                                   int implicitCtor, int isDerived) {
    uint32_t fnIdx = register_fndef(parent, debugName);
    parent->prog->functions[fnIdx].isArrow = 0;

    MLexMode parentMode;
    m_lex_mode_save(&parentMode, &parent->lx);

    Compiler f = {0}; f.restSlot = 0xFFFFFFFFu; f.selfSlot = 0xFFFFFFFFu; f.paramTdzFloor = 0xFFFFFFFFu;
    f.firstDefault = 0xFFFFFFFFu;
    f.privTable = parent->privTable;   /* class-private names see the body */
    f.prog = parent->prog;
    f.enclosing = parent;
    f.isFunction = 1;
    f.isCtor = 1;
    f.defIdx = fnIdx;
    f.homeInstSlot = -1;
    f.homeClsSlot = -1;
    f.homeCtx = 0;
    f.superBase = 0;
    f.superHome = 1; /* a constructor has a [[HomeObject]] — the methods object */
    parent->prog->functions[fnIdx].homeKind = 2;
    f.isDerived = (uint8_t)isDerived;
    parent->prog->functions[fnIdx].isDerivedCtor = (uint8_t)(isDerived != 0);
    parent->prog->functions[fnIdx].isClassCtor = 1;
    f.ctorFields = isDerived ? fields : NULL;
    f.nCtorFields = isDerived ? nFields : 0;
    f.ctorPrivMembers = isDerived ? privMembers : NULL;
    f.nCtorPrivMembers = isDerived ? nPrivMembers : 0;
    f.unit = calloc(1, sizeof(Program));
    if (!f.unit) m_fatal("out of memory");
    lex_init(&f.lx, parent->lx.src, parent->lx.len);
    f.lx.pos = pos;

    uint32_t nparams = 0;

    /* field prelude: instance fields initialize in declaration order.
     * Base constructors run it up front (before params/body); a derived
     * constructor runs it right after each super() call instead. The
     * private prelude runs first (methods & accessors, then private
     * fields) — every private element exists before any initializer of
     * any kind runs (spec), so `#x = this.#m()` works. */
    if (!isDerived) {
        emit_private_prelude(&f, privMembers, nPrivMembers);
        emit_field_prelude(&f, fields, nFields, privMembers, nPrivMembers);
    }

    if (implicitCtor) {
        if (isDerived) {
            /* `constructor(...args) { super(...args) }` — forward every
             * frame argument, then initialize instance fields */
            emit(&f, OP_SUPER_CALL_FORWARD, 0, 0);
            emit_private_prelude(&f, privMembers, nPrivMembers);
            emit_field_prelude(&f, fields, nFields, privMembers, nPrivMembers);
        }
        emit(&f, OP_RETURN_THIS, 0, 0);
        parent->prog->functions[fnIdx].code = f.unit;
        /* the implicit derived constructor forwards all frame arguments;
         * a fixed 64-slot envelope keeps them all on the stack */
        parent->prog->functions[fnIdx].nparams = isDerived ? 64 : 0;
        parent->prog->functions[fnIdx].restSlot = 0xFFFFFFFFu; /* forwards via OP_SUPER_CALL_FORWARD */
        /* never adopted: callers preserve their own stream */
        return fnIdx;
    }

    nparams = parse_params(&f); f.unitNparams = nparams;
    declare_binding(&f, f.lx.pos, xstrdup("arguments"), 0, 1);
    f.prog->functions[f.defIdx].hasArgsSlot = 1;
    flush_param_preludes(&f);
    if (f.isGenerator) emit(&f, OP_GEN_PSTART, 0, 0);
    reserve_home_locals(&f, f.lx.pos); /*  homes */

    Token lb = adv(&f);
    if (lb.type != TOK_LBRACE) cerror(lb.pos, "expected '{' to open constructor");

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
    if (rb.type != TOK_RBRACE) cerror(rb.pos, "expected '}' to close constructor");

    emit(&f, OP_RETURN_THIS, 0, 0); /* constructors return the instance */

    parent->prog->functions[fnIdx].code = f.unit;
    parent->prog->functions[fnIdx].restSlot = f.restSlot;
    parent->prog->functions[fnIdx].firstDefault = f.firstDefault;
    parent->prog->functions[fnIdx].nparams = fixed_nparams(nparams, f.restSlot);
    /* the class fn's span is overwritten in parse_class to
     * cover the whole class literal; this is a valid inner default */
    parent->prog->functions[fnIdx].spanEnd = (uint32_t)f.lastConsumed;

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
 * `extends <name>(.<name>)*` — evaluates at class-definition time and
 * stays on the stack under the constructor and method pairs for
 * OP_MAKE_CLASS_EXT. The accepted shape is a constructor reference
 * (plain identifier or dotted member chain, e.g. `Error`, `http.Server`);
 * anything else is a SyntaxError in the Mikro profile.
 */
void emit_super_class_expr(Compiler* c) {
    /* spec: ClassHeritage is a LeftHandSideExpression — identifier
     * chains (id [. member]*) with optional call suffixes, or any
     * parenthesized / arrow expression whose IsConstructor failure
     * throws at class creation (the VM's TypeError) or builds a null-
     * rooted chain (extends null) */
    Token id = tok(c, 0);
    if (id.type != TOK_ID || is_reserved(id.id)) {
        parse_assignment(c); /* parenthesized, arrow, anything value-shaped */
        return;
    }
    adv(c);
    emit_identifier_read(c, id.id, id.pos);
    free(id.id);
    while (tok(c, 0).type == TOK_DOT) {
        adv(c); /* '.' */
        Token m = adv(c);
        if (m.type != TOK_ID)
            cerror(m.pos, "SyntaxError: expected a property name after '.'");
        uint32_t key = pool_add(c, m_ptr_value(m_string_new(m.id,
                                                  (uint32_t)strlen(m.id))));
        free(m.id);
        emit(c, OP_GET_PROP, key, 0);
    }
    while (tok(c, 0).type == TOK_LPAREN) {
        /* heritage call suffixes: `class C extends composite(...) {}` */
        uint32_t spr = 0;
        uint32_t argc = parse_call_args(c, &spr);
        if (spr) emit(c, OP_CALL_SPREAD, argc, spr);
        else emit(c, OP_CALL, argc, 0);
    }
}

/*
 * parse_class consumes `class [Name] { body }` — token `class` included —
 * and emits the class value on the stack: the constructor closure, then
 * method pairs, then OP_MAKE_CLASS, then statics as function properties.
 */
void parse_class(Compiler* c, int isDecl, size_t classPos) {
    /* the NamedEvaluation hint: an anonymous class expression bound to
     * a declarator/assignment target is named before its static
     * elements evaluate (node 26: statics see this.name). Consume it
     * here — the ctor FnDef's name is stamped at the end of the parse;
     * the VM mints the class fn from it at execution time */
    char* classNameHint = c->classNameHint;
    c->classNameHint = NULL;
    /* the class fn's span: the whole class source, exactly what
     * node prints for C.toString() */
    Token cname = tok(c, 0);
    const char* dbg = "";
    char* cnameOwned = NULL;
    size_t cnamePos = 0;
    if (cname.type == TOK_ID && !str_is(cname, "extends")) {
        if (is_reserved(cname.id))
            cerror(cname.pos, "SyntaxError: '%s' is reserved", cname.id);
        dbg = cname.id; /* borrowed from the token for this function */
        cnameOwned = adv(c).id;
        cnamePos = cname.pos;
    } else if (isDecl) {
        cerror(cname.pos, "SyntaxError: class declarations require a name");
    }

    /* named class expression: the class name is visible inside the body
     * (methods, static field initializers, the constructor) — bind it in
     * the enclosing compilation with an undefined slot; it is assigned
     * once the class value exists (the value stays on the stack as the
     * expression result). Emitted before the `extends` clause so the
     * superclass value lands directly below the constructor on the stack
     * (OP_MAKE_CLASS_EXT's layout). */
    /* the class-name binding (spec classScope). every named class mints
     * it — declarations included: the class scope's binding is a
     * separate, immutable slot the body captures; a declaration keeps
     * both (the outer lexical declaration binding is mutable; the inner
     * classScope binding is not). Emitted before the `extends` clause
     * so the heritage reads it via OP_TDZ_LOCAL and throws. */
    int nceSlot = -1;
    int declSlot = -1;
    if (cnameOwned && isDecl) {
        Binding* b = find_binding_in_scope(c, cnameOwned);
        if (b) declSlot = (int)b->slot; /* the outer declaration binding */
    }
    if (cnameOwned) {
        /* bind it in a synthetic scope the enclosing region never sees,
         * so `var t = class t {}` cannot collide with a region-level t.
         * The seed is M_UNINITIALIZED (the TDZ law): the heritage reads
         * it via OP_TDZ_LOCAL and throws ReferenceError; the real value
         * lands at the MAKE_CLASS point. Engine-minted const: a write
         * throws a runtime TypeError (PutValue order). */
        begin_scope(c);
        /* insert the TDZ cell at the local boundary — the class
         * expression can evaluate inside operand position, where a
         * plain const seed would land above the pending operands and
         * declare_binding would alias the binding against them */
        emit(c, OP_MINT_SLOT, (uint32_t)c->localCount, 0);
        declare_binding(c, cnamePos, xstrdup(cnameOwned), 1, 0);
        c->locals[c->localCount - 1].isClassName = 1;
        nceSlot = (int)c->localCount - 1;
    }

    /* the two homes park in the frame's reserved hidden slots
     * (minted at unit entry — mid-stream binding would re-label operand
     * slots when a class evaluates inside operand context). Populated
     * right after OP_MAKE_CLASS[_EXT] runs (both exist then); the
     * member arms BIND_HOME their closures against these slots. Plain
     * locals — never name-visible (hidden names), no TDZ, freed with
     * the frame. */

    int hasSuper = 0;
    if (str_is(tok(c, 0), "extends")) {
        adv(c); /* 'extends' */
        emit_super_class_expr(c);
        hasSuper = 1;
    }

    Token lb = adv(c);
    if (lb.type != TOK_LBRACE) cerror(lb.pos, "expected '{' to open class body");

    /* the private-element tier: scan the raw body region for declaration
     * sites (one id each), then compile the members against the table.
     * The table is owned here; nested classes save/restore it. */
    PrivTable* savedPrivTable = c->privTable;
    PrivTable* innerTable = calloc(1, sizeof(PrivTable));
    if (!innerTable) m_fatal("out of memory");
    innerTable->parent = savedPrivTable; /* nested classes see outer names */
    c->privTable = innerTable;
    if (memchr(c->lx.src + lb.pos, '#',
               c->lx.len - lb.pos) != NULL)
        scan_class_privates(c, lb.pos);

    ClassField fields[64];
    ClassMember members[64];
    PrivMember privMembers[PRIV_MEMBERS_MAX];
    uint32_t nPrivMembers = 0;
    uint32_t sblockFn[64];
    size_t sblockPos[64];
    uint32_t nSBlocks = 0;
    uint32_t nFields = 0, nMembers = 0;
    uint32_t ctorFnIdx = 0;
    uint32_t ctorPos = 0; /* '(' of the constructor, found in pass one */
    int hasCtor = 0;

    for (;;) {
        Token t = tok(c, 0);
        if (t.type == TOK_ERROR) exit(1);
        if (t.type == TOK_RBRACE) { adv(c); c->lx.afterBlock = 1; break; }
        if (t.type == TOK_EOF) cerror(t.pos, "SyntaxError: unterminated class body");
        if (t.type == TOK_SEMI) { adv(c); continue; }

        if (str_is(t, "static") && tok(c, 1).type == TOK_LBRACE) {
            /* static block — a synthetic zero-param function invoked with
             * this = the class, interleaved with static elements in
             * source order (spec: in-class static blocks) */
            if (nSBlocks >= 64) m_fatal("too many static blocks (profile bound)");
            size_t blkPos = tok(c, 1).pos; /* '{' */
            adv(c); /* 'static'; compile_expr_function consumes from '{' */
            c->homeCtx = 3;
            uint32_t fnIdx = compile_expr_function(c, blkPos, FK_STATIC_BLOCK,
                                                   "static block", 0,0, blkPos);
            c->homeCtx = 2;
            sblockFn[nSBlocks] = fnIdx;
            sblockPos[nSBlocks] = t.pos;
            nSBlocks++;
            continue;
        }
        int isStatic = 0;
        size_t spanPos = 0; /* leftmost non-'static' modifier / the intro
                             * token — the fn's first visual token (the
                             * toString span); `static` drops */
        if (str_is(t, "static") && (tok(c, 1).type == TOK_ID ||
                                    tok(c, 1).type == TOK_LBRACKET ||
                                    tok(c, 1).type == TOK_STAR ||
                                    tok(c, 1).type == TOK_PNAME ||
                                    tok(c, 1).type == TOK_STRING ||
                                    tok(c, 1).type == TOK_NUMBER ||
                                    (str_is(tok(c, 0), "static") &&
                                     str_is(tok(c, 1), "async")))) {
            isStatic = 1;
            adv(c);
            t = tok(c, 0);
        }
        spanPos = t.pos;
        c->homeCtx = isStatic ? 3 : 2; /* members: home = methods obj / ctor */

        int isAsync = 0;
        int cGenKind = 0;
        /* the law, member position: `async` [no LineTerminator]
         * claims the async path; an `async` closed by a line break is a
         * plain member name (a field named async — node 26 probes:
         * `class C { async⏎m(){} }` mints field "async" + method m) */
        if (str_is(t, "async") && !tok(c, 1).nlb &&
            async_name_claim_scan(c)) {
            size_t asyncPos = t.pos;
            /* async method: async name(...); the async-generator flavor
             * (async *m()) parses as genKind 2 — its yields throw the
             * loud runtime refusal (documented-out, the bundle-gate
             * law: real bundles merely declare the shape) */
            adv(c); /* 'async' */
            if (tok(c, 0).type == TOK_STAR) {
                adv(c); /* '*' */
                cGenKind = 2;
            }
            /* V8 truth: `async constructor(){}` (instance) is the hard
             * error; `static async constructor(){}` is a valid static
             * method — checked below with the static flag in hand */
            Token nt = tok(c, 0);
            if (str_is(nt, "constructor") && !isStatic)
                cerror(nt.pos, "SyntaxError: constructors cannot be async");
            t = tok(c, 0);
            isAsync = 1;
            spanPos = asyncPos; /* 'async' is the leftmost visual token */
        }

        /* getters/setters: `get x() {}` / `set x(v) {}` — real accessors
         * (static or not): instance members install onto the prototype
         * object at class creation; statics interleave with the other
         * static elements in source order. Both ride the members table
         * with a kind flag. A method or field named get/set keeps its
         * own path: the key here must be followed by a name token or
         * '[' (methods take '(' right after, fields '=' or ';'). */
        if (t.type == TOK_ID &&
            (str_is(t, "get") || str_is(t, "set")) &&
            (tok(c, 1).type == TOK_ID || tok(c, 1).type == TOK_STRING ||
             tok(c, 1).type == TOK_NUMBER || tok(c, 1).type == TOK_LBRACKET ||
             tok(c, 1).type == TOK_PNAME)) {
            Token gsk = adv(c); /* 'get' | 'set' */
            int kind = str_is(gsk, "set") ? 2 : 1;
            if (gsk.id) free(gsk.id);
            size_t kpos = tok(c, 0).pos;
            char* kn = NULL;      /* owned literal name (null: computed) */
            uint32_t keyFn = 0;   /* computed name: FK_INIT + 1 */
            int knPriv = 0;       /* the key is a private name */
            uint32_t knPrivId = 0;
            Token kt = tok(c, 0);
            if (kt.type == TOK_LBRACKET) {
                adv(c); /* '[' */
                keyFn = compile_expr_function(c, tok(c, 0).pos,
                                              FK_INIT, "computed key", 0,0,
                                              tok(c, 0).pos) + 1;
                Token rb = adv(c);
                if (rb.type != TOK_RBRACKET)
                    cerror(rb.pos, "expected ']' after computed member name");
            } else {
                Token kn2 = adv(c);
                MString* ms;
                if (kn2.type == TOK_ID) {
                    ms = m_string_new(kn2.id, (uint32_t)strlen(kn2.id));
                    free(kn2.id);
                } else if (kn2.type == TOK_STRING) {
                    ms = kn2.str;
                } else if (kn2.type == TOK_PNAME) {
                    const PrivDef* pd = find_priv(c, kn2.id);
                    if (!pd)
                        cerror(kn2.pos, "SyntaxError: Private field '%s' must "
                                        "be declared in an enclosing class",
                                kn2.id);
                    knPriv = 1;
                    knPrivId = pd->id;
                    ms = m_string_new(kn2.id, (uint32_t)strlen(kn2.id));
                    free(kn2.id);
                } else { /* TOK_NUMBER */
                    ms = m_number_string(m_as_double(kn2.num));
                }
                kn = m_str_utf8dup(ms);
                if (!isStatic && strcmp(kn, "constructor") == 0)
                    cerror(kpos,
                           "SyntaxError: class prototype member cannot be "
                           "named 'constructor'");
            }
            if (isStatic && !keyFn && kn &&
                strcmp(kn, "prototype") == 0)
                cerror(kpos,
                       "SyntaxError: Classes may not have a static "
                       "property named 'prototype'");
            if (tok(c, 0).type != TOK_LPAREN)
                cerror(tok(c, 0).pos,
                       "SyntaxError: expected '(' in class accessor");
            uint32_t fnIdx = compile_expr_function(c, tok(c, 0).pos,
                                                   FK_METHOD,
                                                   kind == 2 ? "set" : "get", 0,0,
                                                   spanPos);
            if (knPriv) {
                if (nPrivMembers >= PRIV_MEMBERS_MAX)
                    m_fatal("too many private members (profile bound)");
                privMembers[nPrivMembers++] = (PrivMember){kn, knPrivId,
                    fnIdx, 0, kpos, 0, isStatic, kind};
                continue;
            }
            if (nMembers >= 64) m_fatal("too many class members (profile bound)");
            members[nMembers++] = (ClassMember){kn, fnIdx, kpos, isStatic,
                                                keyFn, kind};
            continue;
        }
        /* generator methods: `*m() {}` — a real method (the child
         * re-lexes from '(' exactly like the plain-method arm below; the
         * FnDef carries isGenerator). Async generators keep their own
         * branch and refuse loudly — the async-iteration tier. */
        if (t.type == TOK_STAR) {
            adv(c); /* '*' */
            Token nm = adv(c);
            if (nm.type == TOK_LBRACKET) {
                /* *[expr]() — the computed-name generator method (the
                 * class-instance face of [Symbol.iterator]-shaped gens).
                 * The computed arm's exact dance with genKind 1: the
                 * key thunk evaluates at class creation, the method's
                 * closure is the value */
                size_t keyPos = nm.pos;
                uint32_t keyFn = compile_expr_function(c, tok(c, 0).pos,
                                                       FK_INIT,
                                                       "computed key", 0, 0,
                                                       tok(c, 0).pos) + 1;
                Token rb = adv(c);
                if (rb.type != TOK_RBRACKET)
                    cerror(rb.pos,
                           "SyntaxError: expected ']' after computed member name");
                if (tok(c, 0).type != TOK_LPAREN)
                    cerror(tok(c, 0).pos,
                           "SyntaxError: expected '(' after computed "
                           "generator method name");
                if (nMembers >= 64) m_fatal("too many class members (profile bound)");
                uint32_t fnIdx =
                    compile_expr_function(c, tok(c, 0).pos, FK_METHOD,
                                          "", 0, 1, spanPos);
                members[nMembers++] =
                    (ClassMember){NULL, fnIdx, keyPos, isStatic, keyFn, 0};
                continue;
            }
            if (nm.type != TOK_ID && nm.type != TOK_PNAME) {
                if (nm.id) free(nm.id);
                cerror(nm.pos, "SyntaxError: expected method name after '*'");
            }
            if (nm.type == TOK_PNAME) {
                const PrivDef* pd = find_priv(c, nm.id);
                if (!pd)
                    cerror(nm.pos, "SyntaxError: Private field '%s' must be "
                                   "declared in an enclosing class", nm.id);
                if (nPrivMembers >= PRIV_MEMBERS_MAX)
                    m_fatal("too many private members (profile bound)");
                uint32_t fnIdx =
                    compile_expr_function(c, tok(c, 0).pos, FK_METHOD,
                                          nm.id, 0, 1, spanPos);
                privMembers[nPrivMembers++] = (PrivMember){xstrdup(nm.id),
                    pd->id, fnIdx, 0, nm.pos, 0, isStatic, 0};
                free(nm.id);
                continue;
            }
            if (!isStatic && strcmp(nm.id, "constructor") == 0)
                cerror(nm.pos, "SyntaxError: Class constructor may not be "
                               "a generator");
            if (isStatic && strcmp(nm.id, "prototype") == 0)
                cerror(nm.pos, "SyntaxError: Classes may not have a static "
                               "property named 'prototype'");
            if (nMembers >= 64) m_fatal("too many class members (profile bound)");
            uint32_t fnIdx =
                compile_expr_function(c, tok(c, 0).pos, FK_METHOD, nm.id,
                                      0, 1, spanPos);
            members[nMembers++] = (ClassMember){xstrdup(nm.id), fnIdx, nm.pos,
                                               isStatic, 0, 0};
            free(nm.id);
            continue;
        }

        if (t.type == TOK_PNAME) {
            /* the private-element tier: private fields and private
             * methods (accessors arrive via the get/set arm above,
             * private generators via the '*' arm) */
            size_t keyPos = t.pos;
            char* pname = xstrdup(t.id); /* owned copy ('#' included) */
            const PrivDef* pd = find_priv(c, pname);
            if (!pd)
                cerror(t.pos,
                       "SyntaxError: Private field '%s' must be declared "
                       "in an enclosing class", pname);
            uint32_t pid = pd->id;
            if (tok(c, 1).type == TOK_LPAREN) {
                /* private method */
                if (nPrivMembers >= PRIV_MEMBERS_MAX)
                    m_fatal("too many private members (profile bound)");
                uint32_t fnIdx =
                    compile_expr_function(c, tok(c, 1).pos, FK_METHOD,
                                          pname, isAsync, cGenKind, spanPos);
                privMembers[nPrivMembers++] = (PrivMember){pname, pid,
                    fnIdx, 0, keyPos, 0, isStatic, 0};
                continue;
            }
            if (isAsync || cGenKind)
                cerror(t.pos,
                       "SyntaxError: expected a private method name");
            /* private field */
            if (nPrivMembers >= PRIV_MEMBERS_MAX)
                m_fatal("too many private members (profile bound)");
            privMembers[nPrivMembers].name = pname;
            privMembers[nPrivMembers].id = pid;
            privMembers[nPrivMembers].fnIdx = UINT32_MAX;
            privMembers[nPrivMembers].defaultPos = 0;
            privMembers[nPrivMembers].keyPos = keyPos;
            privMembers[nPrivMembers].initFn = 0;
            privMembers[nPrivMembers].isStatic = isStatic;
            privMembers[nPrivMembers].kind = 0;
            nPrivMembers++;
            adv(c); /* the private name */
            if (tok(c, 0).type == TOK_ASSIGN) {
                adv(c);
                privMembers[nPrivMembers - 1].defaultPos = tok(c, 0).pos;
                if (isStatic) {
                    /* run the initializer as a synthetic function with
                     * this = the class at install time — mirrors the
                     * public static-field model */
                    uint32_t fnIdx = compile_expr_function(c,
                        privMembers[nPrivMembers - 1].defaultPos,
                        FK_INIT, "static initializer", 0, 0,
                        privMembers[nPrivMembers - 1].defaultPos);
                    privMembers[nPrivMembers - 1].initFn = fnIdx + 1;
                } else {
                    default_expr_skip(c, privMembers[nPrivMembers - 1].defaultPos);
                }
            }
            if (tok(c, 0).type == TOK_SEMI) adv(c);
            continue;
        }

        if ((t.type == TOK_STRING || t.type == TOK_NUMBER) &&
            tok(c, 1).type == TOK_LPAREN) {
            /* literal-name method (`2() {}`, `static "x"() {}`) —
             * spec PropertyName :: NumericLiteral/StringLiteral */
            char* nmText = t.type == TOK_STRING
                ? m_str_utf8dup(t.str)
                : m_str_utf8dup(m_number_string(m_as_double(t.num)));
            if (!isStatic && strcmp(nmText, "constructor") == 0) {
                if (hasCtor)
                    cerror(t.pos, "SyntaxError: more than one constructor");
                if (isAsync)
                    cerror(t.pos, "SyntaxError: constructors cannot be async");
                hasCtor = 1;
                ctorPos = tok(c, 1).pos; /* the '(' position */
                adv(c); adv(c); /* name + '(' */
                skip_parens(c);
                Token lb2 = adv(c);
                if (lb2.type != TOK_LBRACE)
                    cerror(lb2.pos, "expected '{' to open constructor");
                skip_braces(c);
                free(nmText);
                continue;
            }
            if (isStatic && strcmp(nmText, "prototype") == 0)
                cerror(t.pos,
                       "SyntaxError: Classes may not have a static "
                       "property named 'prototype'");
            if (nMembers >= 64) m_fatal("too many class members (profile bound)");
            uint32_t fnIdx = compile_expr_function(c, tok(c, 1).pos,
                                                   FK_METHOD, nmText,
                                                   isAsync, cGenKind, spanPos);
            members[nMembers++] = (ClassMember){nmText, fnIdx, t.pos,
                                               isStatic, 0, 0};
            continue;
        }

        if (t.type == TOK_ID && tok(c, 1).type == TOK_LPAREN) {
            /* method (the constructor is compiled after the whole body,
             * so its field prelude sees every field) */
            if (str_is(t, "constructor") && !isStatic) {
                if (hasCtor)
                    cerror(t.pos, "SyntaxError: more than one constructor");
                hasCtor = 1;
                ctorPos = tok(c, 1).pos; /* the '(' position */
                adv(c); adv(c); /* name + '(' — the child re-lexes from '(' */
                skip_parens(c); /* params; the child re-checks shape */
                Token lb2 = adv(c);
                if (lb2.type != TOK_LBRACE)
                    cerror(lb2.pos, "expected '{' to open constructor");
                skip_braces(c);
                continue;
            }
            /* `static constructor(){}` is a valid static method named
             * "constructor" — the special (non-constructible) shape is
             * only the instance one. The static passes through the
             * member path below like any named method. Only the async
             * instance shape stays the hard error (V8 mirrors). */
            if (str_is(t, "constructor") && isAsync && !isStatic)
                cerror(t.pos, "SyntaxError: constructors cannot be async");
            if (isStatic && str_is(t, "prototype"))
                cerror(t.pos,
                       "SyntaxError: Classes may not have a static "
                       "property named 'prototype'");
            if (nMembers >= 64) m_fatal("too many class members (profile bound)");
            uint32_t fnIdx = compile_expr_function(c, tok(c, 1).pos, FK_METHOD, t.id, isAsync, cGenKind, spanPos);
            members[nMembers++] = (ClassMember){xstrdup(t.id), fnIdx, t.pos,
                                               isStatic, 0, 0};
            continue;
        }

        if (t.type == TOK_LBRACKET) {
            /* computed member name: the key expression compiles as a
             * synthetic FK_INIT function, evaluated at class creation
             * in element order (this = the class for statics, per the
             * static-field model; instance keys eval in the enclosing
             * scope). The old [Symbol.asyncIterator] carve-out rides the
             * general path: Symbol.asyncIterator is a global whose value
             * is the stable flat-symbol string. Method names only —
             * computed field getters/setters stay hard errors. */
            size_t keyPos = t.pos;
            adv(c); /* '[' */
            uint32_t keyFn = compile_expr_function(c, tok(c, 0).pos, FK_INIT,
                                                    "computed key", 0,0,
                                                    tok(c, 0).pos) + 1;
            Token rb = adv(c);
            if (rb.type != TOK_RBRACKET)
                cerror(rb.pos, "expected ']' after computed member name");
            if (tok(c, 0).type != TOK_LPAREN)
                cerror(tok(c, 0).pos,
                       "SyntaxError: only computed METHOD names are in the "
                       "profile (computed fields/accessors are a hard error)");
            if (nMembers >= 64) m_fatal("too many class members (profile bound)");
            uint32_t fnIdx = compile_expr_function(c, tok(c, 0).pos, FK_METHOD,
                                                   "", isAsync,
                                                   cGenKind, spanPos);
            members[nMembers++] = (ClassMember){NULL, fnIdx, keyPos,
                                               isStatic, keyFn, 0};
            continue;
        }
        if (t.type == TOK_ID || t.type == TOK_STRING || t.type == TOK_NUMBER) {
            if (isAsync)
                cerror(t.pos,
                       "SyntaxError: expected an async method after 'async'");
            if (nFields >= 64) m_fatal("too many class fields (profile bound)");
            ClassField* fld = &fields[nFields];
            fld->name = t.type == TOK_ID ? xstrdup(t.id)
                        : (t.type == TOK_STRING ? m_str_utf8dup(t.str)
                                                : m_str_utf8dup(m_number_string(m_as_double(t.num))));
            fld->keyPos = t.pos;
            fld->defaultPos = 0;
            /* (the mikrotrace census): the record lives on an
             * uninitialized stack array — initFn was only assigned in
             * the `= expr` branch, so a declarative no-init static
             * (`static spans;`) read stack garbage as its initializer
             * def index and the install arm sometimes compiled a call
             * to a garbage def with this = the class (the shape-quant
             * crashes the class-bisects chased; the value stored and
             * whether it threw all rode the parse-time C stack).
             */
            fld->initFn = 0;
            fld->isStatic = isStatic;
            adv(c); /* the field name */
            if (tok(c, 0).type == TOK_ASSIGN) {
                adv(c);
                fld->defaultPos = tok(c, 0).pos;
                if (isStatic) {
                    /* run the initializer as a synthetic function with
                     * this = the class at install time — mirrors static
                     * blocks; instance fields stay on the constructor
                     * prelude path (this = the instance) */
                    uint32_t fnIdx = compile_expr_function(c, fld->defaultPos,
                                                           FK_INIT,
                                                           "static initializer",
                                                           0,0, fld->defaultPos);
                    fld->initFn = fnIdx + 1; /* store shifted: 0 means none */
                } else {
                    default_expr_skip(c, fld->defaultPos);
                }
            }
            nFields++;
            if (tok(c, 0).type == TOK_SEMI) adv(c);
            continue;
        }
        cerror(t.pos, "SyntaxError: expected class member");
    }

    c->homeCtx = 0; /* member context over: plain code mints no homes */
    /* the class body's end == the offset just past the '}'
     * adv — capture it now, before the constructor child (whose own
     * stream is synthetic for implicit ctors and whose returned
     * lastConsumed would otherwise zero this) can clobber it */
    size_t classEnd = c->lastConsumed;
    /* the constructor compiles last: fields are all known, and the parent
     * stream is already past the class body — save it and restore after */
    {
        Lexer saveLx = c->lx;
        Token saveBuf[4];
        int saveT = c->tcount;
        memcpy(saveBuf, c->buf, sizeof saveBuf);
        ctorFnIdx = hasCtor
                       ? compile_class_ctor(c, ctorPos, dbg, fields, nFields,
                                            privMembers, nPrivMembers,
                                            0, hasSuper)
                       : compile_class_ctor(c, 0, dbg, fields, nFields,
                                            privMembers, nPrivMembers,
                                            1, hasSuper);
        for (int i = 0; i < c->tcount; i++)
            if (c->buf[i].id) free(c->buf[i].id); /* ctor-child leftovers */
        c->lx = saveLx;
        c->tcount = saveT;
        memcpy(c->buf, saveBuf, sizeof saveBuf);
    }

    /* the class value's toString is the whole class source */
    c->prog->functions[ctorFnIdx].spanStart = (uint32_t)classPos;
    c->prog->functions[ctorFnIdx].spanEnd = (uint32_t)classEnd; /* past '}' */

    /* assemble: [super?, ctor, (name, method)*instance] OP_MAKE_CLASS[_EXT] [statics] */
    /* tier (deviations §32): mint this evaluation's private-name brand
     * before the ctor closure mints — every class-side closure minted
     * from here to OP_END_BRAND (members, key thunks, static blocks,
     * static-field/FK_INIT thunks, arrows inline in the body, and the
     * ctor itself) binds this evaluation's BrandNode at mint. Emitted
     * only when the class declares at least one private name; the
     * pi-list lives in the constant pool as plain numbers */
    uint32_t brandBase = UINT32_MAX, brandN = 0;
    if (innerTable->count > 0) {
        brandBase = pool_add(c, m_number_value(innerTable->entries[0].id));
        for (uint32_t i = 1; i < innerTable->count; i++)
            pool_add(c, m_number_value(innerTable->entries[i].id));
        brandN = innerTable->count;
        emit(c, OP_MINT_BRAND, brandBase, brandN);
    }
    emit(c, OP_CLOSURE, ctorFnIdx, c->prog->functions[ctorFnIdx].nUp);
    for (uint32_t i = 0; i < nMembers; i++) {
        if (members[i].isStatic || members[i].kind) continue; /* accessors install after */
        if (members[i].keyFn) {
            /* computed name: evaluate the key in the enclosing scope.
             * OP_INVOKE retires the stack to its receiver slot and
             * pushes the result — without the undefined placeholder it
             * would eat the ctor closure underneath as `this` and
             * MAKE_CLASS would find a method where the ctor belongs */
            uint32_t kf = members[i].keyFn - 1;
            emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
            emit(c, OP_CLOSURE, kf, c->prog->functions[kf].nUp);
            emit(c, OP_INVOKE, 0, 0);
        } else {
            emit(c, OP_CONST,
                 pool_add(c, m_ptr_value(m_string_new(members[i].name,
                                                      (uint32_t)strlen(members[i].name)))), 0);
        }
        emit(c, OP_CLOSURE, members[i].fnIdx,
             c->prog->functions[members[i].fnIdx].nUp);
    }
    uint32_t nInst = 0;
    for (uint32_t i = 0; i < nMembers; i++)
        nInst += (members[i].isStatic || members[i].kind) ? 0 : 1;
    emit(c, hasSuper ? OP_MAKE_CLASS_EXT : OP_MAKE_CLASS, ctorFnIdx, nInst);
    /* park the two homes in the hidden slots — every member
     * minted after this point binds their [[HomeObject]] from these.
     * GET_PROP pops its receiver, so dup the class value: the homes
     * block must leave [class] behind for the member phases. */
    emit(c, OP_DUP, 0, 0);
    emit(c, OP_GET_PROP,
         pool_add(c, m_ptr_value(m_string_new("prototype", 9))), 0);
    emit(c, OP_SET_LOCAL, (uint32_t)c->homeInstSlot, 0);
    emit(c, OP_POP, 0, 0);
    emit(c, OP_SET_LOCAL, (uint32_t)c->homeClsSlot, 0);

    /* named-class bindings bind before any static element runs (spec:
     * static blocks see the class). The class value stays on the stack
     * (SET_LOCAL keeps it there). The late assignment below is the same
     * store for the declaration's outer binding, kept for the
     * declare-at-end path. */
    if (nceSlot >= 0) emit(c, OP_SET_LOCAL, (uint32_t)nceSlot, 0);
    if (declSlot >= 0) emit(c, OP_SET_LOCAL, (uint32_t)declSlot, 0);
    if (classNameHint) {
        /* stamp the ctor FnDef's name — static FK_INIT units and the
         * minted class fn both read it at execution time (two-phase).
         * A declared name always wins over the hint (spec:
         * NamedEvaluation only touches anonymous definitions). */
        FnDef* d = &c->prog->functions[ctorFnIdx];
        if (d->name && d->name[0] == '\0') {
            free(d->name);
            d->name = classNameHint; /* ownership transfers */
        } else {
            free(classNameHint);
        }
        classNameHint = NULL;
    }

    /* private instance method/accessor closures mint once here, in the
     * class-mint frame (the enclosing scope — their isLocal capture cells
     * are this frame's slots): one closure per member per class, spec
     * identity, and the ctor prelude installs them per instance from the
     * ctor's FnProp side slot. */
    {
        uint32_t pfi = 0;
        for (uint32_t i = 0; i < nPrivMembers; i++) {
            const PrivMember* pm = &privMembers[i];
            if (pm->isStatic) continue; /* statics install in the statics interleave */
            if (pm->fnIdx == UINT32_MAX) continue; /* fields */
            emit(c, OP_CLOSURE, pm->fnIdx,
                 c->prog->functions[pm->fnIdx].nUp);
            emit(c, OP_BIND_HOME, (uint32_t)c->homeInstSlot, 0); /*   */
            emit(c, OP_SET_CLASS_PRIV, pfi, pm->id);
            pfi++;
        }
    }

    /* instance accessors install onto the class's prototype object in
     * source order. A same-named method later in source replaces them
     * (spec: later definitions win) — already installed by the
     * MAKE_CLASS pairs, so the earlier accessor's install is skipped;
     * otherwise the install purges the method's data record truthfully.
     * Computed names resolve pairwise at runtime; only the
     * accessor-before-later-same-named-method order is runtime-blind. */
    for (uint32_t i = 0; i < nMembers; i++) {
        if (members[i].isStatic || !members[i].kind) continue;
        int dead = 0;
        if (members[i].name) {
            for (uint32_t j = 0; j < nMembers && !dead; j++)
                dead = members[j].kind == 0 && members[j].name &&
                       !members[j].isStatic &&
                       members[j].namePos > members[i].namePos &&
                       strcmp(members[j].name, members[i].name) == 0;
        }
        if (dead) continue; /* a later method of the same name won */
        emit(c, OP_DUP, 0, 0); /* [class, class] */
        emit(c, OP_GET_PROP,
             pool_add(c, m_ptr_value(m_string_new("prototype", 9))), 0);
        /* [class, methodsObj] */
        if (members[i].keyFn) {
            /* the computed-key thunk invoke: an explicit undefined
             * receiver slot below the callee (the invoke retires the
             * stack back to the object) */
            uint32_t kf = members[i].keyFn - 1;
            emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
            emit(c, OP_CLOSURE, kf, c->prog->functions[kf].nUp);
            emit(c, OP_INVOKE, 0, 0);
        } else {
            emit(c, OP_CONST,
                 pool_add(c, m_ptr_value(m_string_new(members[i].name,
                         (uint32_t)strlen(members[i].name)))), 0);
        }
        /* the absent side carries undefined; the VM arm merges
         * get-x/set-x pairs into one accessor */
        if (members[i].kind == 2)
            emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
        emit(c, OP_CLOSURE, members[i].fnIdx,
             c->prog->functions[members[i].fnIdx].nUp);
        if (members[i].kind == 1)
            emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
        emit(c, OP_OBJ_ACCESSOR, 0, 1); /* non-enumerable (spec) */
        emit(c, OP_POP, 0, 0); /* the methods object */
    }

    /* static elements install in two phases (spec ClassDefinitionEvaluation,
     * node probed): methods and accessors (public + private) mint first in
     * source order — their minting is not user-observable; then static
     * blocks and static field initializers (public + private) evaluate in
     * source order, interleaved — those are user-observable. The own-key
     * order the class shows afterwards: integer statics ascending (enum
     * law), then length, name, prototype, then methods in source order,
     * then fields in source order. */
    /* static methods and accessors, source order */
    {
        uint32_t mi = 0, pi = 0;
        for (;;) {
            while (mi < nMembers && !members[mi].isStatic) mi++;
            while (pi < nPrivMembers && !privMembers[pi].isStatic) pi++;
            int haveMethod = mi < nMembers, havePriv = pi < nPrivMembers;
            if (!haveMethod && !havePriv) break;
            size_t mpos = haveMethod ? members[mi].namePos : (size_t)-1;
            size_t ppos = havePriv ? privMembers[pi].keyPos : (size_t)-1;
            if (havePriv && (ppos <= mpos || !haveMethod)) {
                const PrivMember* pm = &privMembers[pi];
                if (pm->fnIdx == UINT32_MAX) { pi++; continue; /* fields:   */ }
                size_t keyPos = pm->keyPos;
                uint32_t who = pool_add(c,
                    m_ptr_value(m_string_new(pm->name,
                                             (uint32_t)strlen(pm->name))));
                emit(c, OP_DUP, 0, 0); /* [cls, cls] */
                if (pm->kind == 0) {
                    emit(c, OP_CLOSURE, pm->fnIdx,
                         c->prog->functions[pm->fnIdx].nUp);
                    emit(c, OP_BIND_HOME, (uint32_t)c->homeClsSlot, 0); /*   */
                    emit(c, OP_INIT_PRIV_METHOD, pm->id, who);
                    emit(c, OP_POP, 0, 0);
                } else {
                    if (pm->kind == 2)
                        emit(c, OP_CONST,
                             pool_add(c, M_UNDEFINED), 0);
                    else {
                        emit(c, OP_CLOSURE, pm->fnIdx,
                             c->prog->functions[pm->fnIdx].nUp);
                        emit(c, OP_BIND_HOME, (uint32_t)c->homeClsSlot, 0); /*   */
                    }
                    if (pm->kind == 2) {
                        emit(c, OP_CLOSURE, pm->fnIdx,
                             c->prog->functions[pm->fnIdx].nUp);
                        emit(c, OP_BIND_HOME, (uint32_t)c->homeClsSlot, 0); /*   */
                    } else emit(c, OP_CONST,
                              pool_add(c, M_UNDEFINED), 0);
                    emit(c, OP_INIT_PRIV_ACCESSOR, pm->id, who);
                }
                (void)keyPos;
                pi++;
                continue;
            }
            emit(c, OP_DUP, 0, 0); /* [class, class] */
            if (members[mi].kind) {
                if (members[mi].keyFn) {
                    uint32_t kf = members[mi].keyFn - 1;
                    emit(c, OP_DUP, 0, 0); /* this for the key eval */
                    emit(c, OP_CLOSURE, kf, c->prog->functions[kf].nUp);
                    emit(c, OP_INVOKE, 0, 0);
                    emit(c, OP_STATIC_KEY_GUARD, 0, 0);
                } else {
                    emit(c, OP_CONST,
                         pool_add(c, m_ptr_value(m_string_new(
                             members[mi].name,
                             (uint32_t)strlen(members[mi].name)))), 0);
                }
                if (members[mi].kind == 2)
                    emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
                emit(c, OP_CLOSURE, members[mi].fnIdx,
                     c->prog->functions[members[mi].fnIdx].nUp);
                if (members[mi].kind == 1)
                    emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
                emit(c, OP_OBJ_ACCESSOR, 0, 1); /* non-enumerable (spec) */
                emit(c, OP_POP, 0, 0);
                mi++;
                continue;
            }
            if (members[mi].keyFn) {
                uint32_t kf = members[mi].keyFn - 1;
                emit(c, OP_DUP, 0, 0);
                emit(c, OP_CLOSURE, kf, c->prog->functions[kf].nUp);
                emit(c, OP_INVOKE, 0, 0);
                emit(c, OP_STATIC_KEY_GUARD, 0, 0);
                emit(c, OP_CLOSURE, members[mi].fnIdx,
                     c->prog->functions[members[mi].fnIdx].nUp);
                emit(c, OP_BIND_HOME, (uint32_t)c->homeClsSlot, 0); /*   */
                emit(c, OP_SET_INDEX, 0, 1); /* non-enumerable (spec) */
            } else {
                emit(c, OP_CLOSURE, members[mi].fnIdx,
                     c->prog->functions[members[mi].fnIdx].nUp);
                emit(c, OP_BIND_HOME, (uint32_t)c->homeClsSlot, 0); /*   */
                emit(c, OP_SET_PROP,
                     pool_add(c, m_ptr_value(m_string_new(members[mi].name,
                                                          (uint32_t)strlen(members[mi].name)))), 1);
            }
            emit(c, OP_POP, 0, 0);
            mi++;
        }
    }
    /* static blocks and field initializers, source order */
    {
        uint32_t fi = 0, si = 0, pi = 0;
        for (;;) {
            while (fi < nFields && !fields[fi].isStatic) fi++;
            while (pi < nPrivMembers && !privMembers[pi].isStatic) pi++;
            int haveField = fi < nFields,
                haveBlock = si < nSBlocks, havePriv = pi < nPrivMembers;
            if (!haveField && !haveBlock && !havePriv) break;
            size_t fpos = haveField ? fields[fi].keyPos : (size_t)-1;
            size_t bpos = haveBlock ? sblockPos[si] : (size_t)-1;
            size_t ppos = havePriv ? privMembers[pi].keyPos : (size_t)-1;
            size_t first = fpos < bpos ? fpos : bpos;
            if (havePriv && ppos < first) first = ppos;
            if (havePriv && ppos == first) {
                const PrivMember* pm = &privMembers[pi];
                uint32_t who = pool_add(c,
                    m_ptr_value(m_string_new(pm->name,
                                             (uint32_t)strlen(pm->name))));
                emit(c, OP_DUP, 0, 0); /* [cls, cls] */
                if (pm->fnIdx != UINT32_MAX) {
                    /* private static method: already minted in ;
                     * nothing to do here but keep source-order position */
                    pi++;
                    continue;
                } else if (pm->initFn) {
                    /* the initializer runs with this = the class */
                    uint32_t fn = pm->initFn - 1;
                    emit(c, OP_DUP, 0, 0); /* [cls, cls, cls] */
                    emit(c, OP_CLOSURE, fn, c->prog->functions[fn].nUp);
                    emit(c, OP_BIND_HOME, (uint32_t)c->homeClsSlot, 0); /*   */
                    emit(c, OP_INVOKE, 0, 0); /* pushes the value */
                    emit_infer_fn_name_top(c, pm->defaultPos,
                                           pm->name, UINT32_MAX);
                    emit(c, OP_INIT_PRIV_FIELD, pm->id, who);
                    emit(c, OP_POP, 0, 0);
                } else {
                    emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
                    emit(c, OP_INIT_PRIV_FIELD, pm->id, who);
                    emit(c, OP_POP, 0, 0);
                }
                pi++;
                continue;
            }
            if (haveBlock && bpos == first) {
                emit(c, OP_DUP, 0, 0); /* [class, class] */
                emit(c, OP_CLOSURE, sblockFn[si],
                     c->prog->functions[sblockFn[si]].nUp);
                emit(c, OP_BIND_HOME, (uint32_t)c->homeClsSlot, 0); /*   */
                emit(c, OP_INVOKE, 0, 0); /* this = the class */
                emit(c, OP_POP, 0, 0);
                si++;
                continue;
            }
            emit(c, OP_DUP, 0, 0); /* [class, class] */
            if (fields[fi].initFn) {
                emit(c, OP_DUP, 0, 0);
                uint32_t fn = fields[fi].initFn - 1;
                emit(c, OP_CLOSURE, fn,
                     c->prog->functions[fn].nUp);
                emit(c, OP_BIND_HOME, (uint32_t)c->homeClsSlot, 0); /*   */
                emit(c, OP_INVOKE, 0, 0); /* pushes the initializer */
                emit_infer_fn_name_top(c, fields[fi].defaultPos,
                                       fields[fi].name, UINT32_MAX);
            } else {
                emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
            }
            emit(c, OP_SET_PROP,
                 pool_add(c, m_ptr_value(m_string_new(fields[fi].name,
                                                      (uint32_t)strlen(fields[fi].name)))), 0);
            emit(c, OP_POP, 0, 0);
            fi++;
        }
    }

    /* tier (deviations §32): close the brand mint scope — closures minted
     * from here on belong to the enclosing unit's chain, never to this
     * evaluation's node */
    if (brandN) emit(c, OP_END_BRAND, 0, 0);

    /* assign the named-class-expression binding now the class exists —
     * no pop: the class value stays on the stack as the expression's
     * result (SET_LOCAL keeps it there) */
    if (nceSlot >= 0) {
        emit(c, OP_SET_LOCAL, (uint32_t)nceSlot, 0);
        /* (fixed): a named class expression evaluates inside
         * operand positions (call args, ternary/typeof operands) — the
         * name cell is inserted at the local boundary by OP_MINT_SLOT
         * (the pending operand region shifts up), so arg accounting is
         * exact in every position */
        /* Retire the synthetic binding without reusing its slot: the
         * class value must keep live, stable memory for cells captured
         * in the class body (a dead-slot drop would let later pushes —
         * e.g. GET_GLOBAL right after — recycle the slot, corrupting
         * those cells). Keep the slot allocated; unlink the name so
         * resolution no longer sees it (spec: the class name is out of
         * scope after the expression). localCount stays nceSlot+1. */
        CScope* s = c->scope;
        c->scope = s->parent;
        free(s);
        free(c->locals[nceSlot].name);
        c->locals[nceSlot].name = NULL;
    }

    if (isDecl) {
        char* name = cnameOwned;
        if (!name) m_fatal("internal: class declaration without a name");
        if (tok(c, 0).type == TOK_SEMI) adv(c);
        Binding* b = find_binding_in_scope(c, name);
        if (b) {
            emit(c, OP_SET_LOCAL, b->slot, 0);
            emit(c, OP_POP, 0, 0);
            free(name);
        } else {
            declare_binding(c, lb.pos, name, 1, 0); /* takes ownership; class
                                                    declarations are const */
        }
    } else if (cnameOwned) {
        free(cnameOwned);
    }

    for (uint32_t i = 0; i < nMembers; i++) free(members[i].name);
    for (uint32_t i = 0; i < nFields; i++) free(fields[i].name);
    for (uint32_t i = 0; i < nPrivMembers; i++) free(privMembers[i].name);
    /* the class-private table dies with the class; the parent scope's
     * table (if any) is restored for the outer class */
    if (c->privTable) {
        for (uint32_t i = 0; i < c->privTable->count; i++)
            free(c->privTable->entries[i].name);
        free(c->privTable->entries);
        free(c->privTable);
    }
    c->privTable = savedPrivTable;
}
