/*
 * compile-scan.c — the declaration-prescan machinery.
 *
 * The RegionScan machinery that drives block-scoped hoisting: the
 * hoist/let/import prescan over a throwaway lexer (scan_region et al.),
 * the function-body scan skip (scan_skip_function_*), pattern scanning,
 * import-clause scanning, and enter_region (binding installation +
 * FnDef registration at scope entry). See compile-internal.h for the
 * shared implementation face. The corpus byte-diff pins behavior.
 */
#include "compile-internal.h"
#include "lex.h"
/* m_module_index_n declared locally — the engine needs no runtime
 * includes (the layering law; canonical prototype in modules.h) */
int m_module_index_n(const char* bytes, uint32_t len);

/* — function compilation — */

/* consume a declared function's '(' params ')' '{' body '}' — the name is
 * already consumed; used by the hoist prescan */
static void scan_skip_function_after_name(Lexer* lx) {
    Token lp = lex_next(lx);
    if (lp.type == TOK_ERROR) exit(1);
    if (lp.id) free(lp.id);
    if (lp.type != TOK_LPAREN)
        cerror(lp.pos, "expected '(' after function name");
    int pd = 1;
    while (pd > 0) {
        Token p = lex_next(lx);
        if (p.type == TOK_EOF || p.type == TOK_ERROR)
            cerror(p.pos, "unbalanced '(' in function header");
        if (p.id) free(p.id);
        if (p.type == TOK_LPAREN) pd++;
        else if (p.type == TOK_RPAREN) pd--;
    }
    int bd = 0;
    Token lb = lex_next(lx);
    if (lb.type == TOK_ERROR) exit(1);
    if (lb.id) free(lb.id);
    if (lb.type != TOK_LBRACE)
        cerror(lb.pos, "expected '{' to open function body");
    bd = 1;
    while (bd > 0) {
        Token b = lex_next(lx);
        if (b.type == TOK_EOF || b.type == TOK_ERROR)
            cerror(b.pos, "unbalanced '{' in function body");
        if (b.id) free(b.id);
        if (b.type == TOK_LBRACE) bd++;
        else if (b.type == TOK_RBRACE) bd--;
    }
}

/* consume an expression-position function: [*] [name] '(' params ')' '{' body '}' */
static void scan_skip_function_expr(Lexer* lx) {
    Token t = lex_next(lx); /* optional star/name, else '(' */
    if (t.type == TOK_ERROR) exit(1);
    if (t.type == TOK_STAR) {
        /* an anonymous generator expression : the *' is followed by
         * the same [name] '(' shape; no bindings change hands */
        if (t.id) free(t.id);
        t = lex_next(lx);
        if (t.type == TOK_ERROR) exit(1);
    }
    if (t.type == TOK_ID) {
        free(t.id);
        Token lp = lex_next(lx);
        if (lp.type == TOK_ERROR) exit(1);
        if (lp.id) free(lp.id);
        if (lp.type != TOK_LPAREN) cerror(lp.pos, "expected '(' after function name");
    } else if (t.type != TOK_LPAREN) {
        if (t.id) free(t.id);
        cerror(t.pos, "internal: malformed function expression");
    }

    int pd = 1;
    while (pd > 0) {
        Token p = lex_next(lx);
        if (p.type == TOK_EOF || p.type == TOK_ERROR)
            cerror(p.pos, "unbalanced '(' in function header");
        if (p.id) free(p.id);
        if (p.type == TOK_LPAREN) pd++;
        else if (p.type == TOK_RPAREN) pd--;
    }
    Token lb = lex_next(lx);
    if (lb.type == TOK_ERROR) exit(1);
    if (lb.id) free(lb.id);
    if (lb.type != TOK_LBRACE)
        cerror(lb.pos, "expected '{' to open function body");
    int bd = 1;
    while (bd > 0) {
        Token b = lex_next(lx);
        if (b.type == TOK_EOF || b.type == TOK_ERROR)
            cerror(b.pos, "unbalanced '{' in function body");
        if (b.id) free(b.id);
        if (b.type == TOK_LBRACE) bd++;
        else if (b.type == TOK_RBRACE) bd--;
    }
}

/*
 * Prescan a region (top level until EOF, or a block until its closing '}'):
 * collect every declaration so that all bindings exist before any code in
 * the region compiles — which is what JavaScript semantics require (inner
 * code may reference bindings declared later textually; TDZ is a runtime
 * concern we approximate with undefined, documented in the profile).
 *
 * Consumes and frees its tokens. Tracks braces and parens; function
 * bodies are consumed whole: they are their own regions.
 */
/* — pattern prescan —
 * `let/const/var {a, b: c, d = 1} = o` and `[x, ...r] = arr` declare the
 * leaf names (a, c, d / x, r). The scanner records them so region hoisting
 * works exactly as for plain declarators; structure and defaults are
 * skipped balanced. Mirrored by the parser's parse_pattern_build: the two
 * must recognize the same shapes. Token lookahead here is unget-based
 * (rewind lx->pos — safe outside template bodies, which lex opaque). */

static void lex_unget(Lexer* lx, Token t) {
    lx->pos = t.pos; /* re-lexes the same token from this offset */
    if (t.id) free(t.id);
}

static void scan_record_let(RegionScan* rs, char* name, int isConst, int isVar,
                             size_t pos) {
    rs->lets = realloc(rs->lets, sizeof(LetRec) * (size_t)(rs->letCount + 1));
    if (!rs->lets) m_fatal("out of memory");
    rs->lets[rs->letCount++] = (LetRec){name, isConst, isVar, pos};
}

/* skip a default expression: consume until a pattern-level ',' or the
 * enclosing pattern's closer, balancing (), [], {} (arrow bodies nest
 * braces legally inside defaults) */
static void scan_skip_default(Lexer* lx) {
    int depth = 0;
    for (;;) {
        Token t = lex_next(lx);
        if (t.type == TOK_ERROR) exit(1);
        if (t.type == TOK_EOF) cerror(t.pos, "SyntaxError: unterminated pattern");
        switch (t.type) {
            case TOK_LPAREN:
            case TOK_LBRACKET:
            case TOK_LBRACE:
                depth++;
                continue;
            case TOK_RPAREN:
            case TOK_RBRACKET:
            case TOK_RBRACE:
                if (depth) {
                    depth--;
                    continue;
                }
                lex_unget(lx, t); /* the pattern's own closer */
                return;
            case TOK_COMMA:
                if (depth == 0) {
                    lex_unget(lx, t); /* next element's separator */
                    return;
                }
                continue;
            default:
                if (t.id) free(t.id);
                continue;
        }
    }
}

/* flavor: 1 object `{...}`, 0 array `[...]`. The opener is already
 * consumed. */
/* the shared refusal text for member-target destructuring — scanner
 * and parser must agree on the exact wording: the t262 classifier
 * boundary-classes on the phrase */

static void scan_pattern(Lexer* lx, RegionScan* rs, int isConst, int isVar,
                         int isObj) {
    for (;;) {
        Token t = lex_next(lx);
        if (t.type == TOK_ERROR) exit(1);
        if (t.type == TOK_EOF) cerror(t.pos, "SyntaxError: unterminated pattern");

        if (isObj && t.type == TOK_RBRACE) break;
        if (!isObj && t.type == TOK_RBRACKET) break;
        if (t.type == TOK_COMMA) continue; /* separator / array elision */

        if (t.type == TOK_ELLIPSIS) {
            Token name = lex_next(lx);
            if (name.type != TOK_ID || !name.id)
                cerror(name.pos, "SyntaxError: rest destructuring targets beyond a "
                         "plain name are not in the Mikro profile "
                         "(await the pattern-targets tier)");
            Token pk2 = lex_next(lx);
            if (pk2.type == TOK_ERROR) exit(1);
            if (pk2.type == TOK_DOT || pk2.type == TOK_LBRACKET)
                cerror(pk2.pos, "SyntaxError: %s", PATTERN_MEMBER_MSG);
            lex_unget(lx, pk2);
            if (is_reserved(name.id))
                cerror(name.pos, "SyntaxError: '%s' is reserved", name.id);
            scan_record_let(rs, name.id, isConst, isVar, name.pos);
            continue; /* ']' or '}' must follow: checked next iteration */
        }

        if (isObj) {
            if (t.type != TOK_ID && t.type != TOK_STRING && t.type != TOK_NUMBER) {
                /* a `[` key is a computed key — the out-of-profile refusal (the
                 * async-iteration census surfaced the shape; the scan
                 * must agree with the builder's identical check). NOTE
                 * the braces: an unbraced if-else-ladder runs its last
                 * cerror unconditionally — the dangling-form trap */
                if (t.type == TOK_LBRACKET)
                    cerror(t.pos, "SyntaxError: computed keys in "
                           "destructuring patterns are not in the Mikro "
                           "profile (await the pattern-computed-keys "
                           "tier)");
                cerror(t.pos, "SyntaxError: expected property key in pattern");
            }
            char* keyText = t.type == TOK_ID ? t.id : NULL;
            size_t keyPos = t.pos;
            if (t.type == TOK_STRING && t.str) {
                keyText = m_str_utf8dup(t.str);
                /* NOTE: string keys are recorded only when they bind
                 * shorthand-style; renames re-check with the target name */
            }
            if (t.type == TOK_NUMBER) keyText = NULL;
            Token nx = lex_next(lx);
            if (nx.type == TOK_ERROR) exit(1);
            if (nx.type == TOK_COLON) {
                if (keyText) free(keyText);
                Token tgt = lex_next(lx);
                if (tgt.type == TOK_ERROR) exit(1);
                if (tgt.type == TOK_LBRACE || tgt.type == TOK_LBRACKET) {
                    scan_pattern(lx, rs, isConst, isVar, tgt.type == TOK_LBRACE);
                } else if (tgt.type == TOK_ID) {
                    Token pk2 = lex_next(lx);
                    if (pk2.type == TOK_ERROR) exit(1);
                    if (pk2.type == TOK_DOT || pk2.type == TOK_LBRACKET)
                        cerror(pk2.pos, "SyntaxError: %s", PATTERN_MEMBER_MSG);
                    lex_unget(lx, pk2);
                    if (is_reserved(tgt.id))
                        cerror(tgt.pos, "SyntaxError: '%s' is reserved", tgt.id);
                    scan_record_let(rs, tgt.id, isConst, isVar, tgt.pos);
                } else {
                    cerror(tgt.pos, "SyntaxError: expected binding name in pattern");
                }
                Token d = lex_next(lx);
                if (d.type == TOK_ERROR) exit(1);
                if (d.type == TOK_ASSIGN) {
                    scan_skip_default(lx);
                } else {
                    lex_unget(lx, d);
                }
                continue;
            }
            if (nx.type == TOK_ASSIGN) {
                /* shorthand with default: `{ a = 1 }` binds a */
                if (!keyText)
                    cerror(keyPos, "SyntaxError: expected binding name in pattern");
                if (is_reserved(keyText))
                    cerror(keyPos, "SyntaxError: '%s' is reserved", keyText);
                scan_record_let(rs, keyText, isConst, isVar, keyPos);
                scan_skip_default(lx);
                continue;
            }
            /* plain shorthand: `{ a }` binds a — nx is ',' or '}' */
            if (nx.type != TOK_COMMA && nx.type != TOK_RBRACE)
                cerror(nx.pos, "SyntaxError: expected ':' or '=' in pattern");
            if (!keyText)
                cerror(keyPos, "SyntaxError: expected binding name in pattern");
            if (is_reserved(keyText))
                cerror(keyPos, "SyntaxError: '%s' is reserved", keyText);
            scan_record_let(rs, keyText, isConst, isVar, keyPos);
            lex_unget(lx, nx);
            continue;
        }

        /* array element */
        if (t.type == TOK_LBRACE || t.type == TOK_LBRACKET) {
            scan_pattern(lx, rs, isConst, isVar, t.type == TOK_LBRACE);
            Token d = lex_next(lx);
            if (d.type == TOK_ERROR) exit(1);
            if (d.type == TOK_ASSIGN) scan_skip_default(lx);
            else lex_unget(lx, d);
            continue;
        }
        if (t.type == TOK_ID) {
            Token nx = lex_next(lx);
            if (nx.type == TOK_ERROR) exit(1);
            if (nx.type == TOK_DOT || nx.type == TOK_LBRACKET)
                cerror(nx.pos, "SyntaxError: %s", PATTERN_MEMBER_MSG); /* parser parity */
            if (is_reserved(t.id))
                cerror(t.pos, "SyntaxError: '%s' is reserved", t.id);
            scan_record_let(rs, t.id, isConst, isVar, t.pos);
            if (nx.type == TOK_ASSIGN) scan_skip_default(lx);
            else lex_unget(lx, nx);
            continue;
        }
        cerror(t.pos, "SyntaxError: expected binding in array pattern");
    }
}

/* skip `extends name (.name)*` — the same shape emit_super_class_expr
 * accepts — returning the token after the chain. */
static Token skip_super_class_expr(Lexer* lx) {
    /* mirrors emit_super_class_expr's widened shape: the same
     * LeftHandSideExpression the spec allows — an id chain with call
     * suffixes, or a parenthesized (possibly arrow) expression */
    Token t = lex_next(lx);
    if (t.type == TOK_ERROR) exit(1);
    if (t.type == TOK_LPAREN) {
        /* a parenthesized LHS: skip the balanced group (the parser
         * evaluates it for real; IsConstructor fails there) */
        int pd = 1;
        while (pd > 0) {
            if (t.id) free(t.id);
            t = lex_next(lx);
            if (t.type == TOK_ERROR) exit(1);
            if (t.type == TOK_LPAREN) pd++;
            else if (t.type == TOK_RPAREN) pd--;
        }
        if (t.id) free(t.id);
        t = lex_next(lx);
    } else if (t.type == TOK_ID) {
        if (t.id) free(t.id);
        t = lex_next(lx);
    } else if (t.type == TOK_NUMBER || t.type == TOK_STRING) {
        /* V8 (and the t262 tests) accept literal heritage expressions
         * and throw TypeError at runtime via the VM's IsConstructor
         * check — skip the single-token primary the same way. (True/
         * false/null/undefined ride the id path above: identifier
         * reads put their values on the stack for the same check.) */
        if (t.id) free(t.id);
        t = lex_next(lx);
    } else {
        cerror(t.pos, "SyntaxError: expected a constructor name after 'extends'");
        /* unreachable — cerror exits */
        return t;
    }
    for (;;) {
        if (t.type == TOK_ERROR) exit(1);
        if (t.type == TOK_DOT) {
            if (t.id) free(t.id);
            Token m = lex_next(lx);
            if (m.type == TOK_ERROR) exit(1);
            if (m.type != TOK_ID)
                cerror(m.pos, "SyntaxError: expected a property name after '.'");
            if (m.id) free(m.id);
        } else if (t.type == TOK_LPAREN) {
            /* call suffix: skip the balanced argument group */
            int pd = 1;
            while (pd > 0) {
                if (t.id) free(t.id);
                t = lex_next(lx);
                if (t.type == TOK_ERROR) exit(1);
                if (t.type == TOK_LPAREN) pd++;
                else if (t.type == TOK_RPAREN) pd--;
            }
        } else {
            return t;
        }
        t = lex_next(lx);
    }
}

/* skip `class [Name] { body }` — balanced braces; the name is optional
 * (class expressions); the caller decides whether to record it. Mirrors
 * parse_class's shape rules so scan and parse reject identically. */
static void scan_skip_class(Lexer* lx) {
    Token nx = lex_next(lx);
    if (nx.type == TOK_ERROR) exit(1);
    if (nx.type == TOK_ID && nx.id && strcmp(nx.id, "extends") == 0) {
        free(nx.id); /* anonymous class expression with inheritance */
        nx = skip_super_class_expr(lx);
    }
    if (nx.type != TOK_LBRACE) {
        if (nx.type != TOK_ID)
            cerror(nx.pos, "SyntaxError: expected class name or '{'");
        free(nx.id); /* the optional binding name */
        nx = lex_next(lx);
        if (nx.type == TOK_ERROR) exit(1);
        if (nx.type == TOK_ID && nx.id && strcmp(nx.id, "extends") == 0) {
            free(nx.id);
            nx = skip_super_class_expr(lx);
        }
    }
    if (nx.type == TOK_ERROR) exit(1);
    if (nx.type != TOK_LBRACE)
        cerror(nx.pos, "SyntaxError: expected '{' to open class body");
    int depth = 1;
    while (depth > 0) {
        Token k = lex_next(lx);
        if (k.type == TOK_EOF || k.type == TOK_ERROR)
            cerror(k.pos, "SyntaxError: unbalanced '{' in class body");
        if (k.id) free(k.id);
        if (k.type == TOK_LBRACE) depth++;
        else if (k.type == TOK_RBRACE) depth--;
    }
}

/*
 * Import declarations bind like hoisted functions: the clause is scanned
 * here, the bindings are instantiated at region entry (before any region
 * statement executes), exactly the ESM hoisting rule. The module namespace
 * objects are compiler-known (the builtin registry), so initialization
 * is `OP_LOAD_MODULE midx; OP_GET_PROP "imported"`.
 *
 * Forms accepted by the slice: `import "node:x"` (side effect), 
 * `import { a, b as c } from "node:x"`. Default imports, namespace imports
 * and unknown specifiers are hard SyntaxErrors — either here (region scan)
 * or in the parse pass — never a silent misbinding.
 */
/* Scan '{ a, b as c } from "spec"' — lx positioned at '{' — and record
 * every named binding, plus `defaultLocal` (owned or null) as a default
 * import bound to the module namespace object. */
static void scan_named_imports(Lexer* lx, RegionScan* rs, size_t importPos,
                               char* defaultLocal) {
    typedef struct { char* imported; char* local; } Pending;
    Pending pend[128];
    uint32_t npend = 0;
    for (;;) {
        Token n = lex_next(lx);
        if (n.type == TOK_ERROR) { rs->err = 1; return; }
        if (n.type == TOK_RBRACE) break;
        if (n.type != TOK_ID || !n.id) return; /* parse pass reports */
        char* imported = xstrdup(n.id);
        char* local = imported;
        Token a = lex_next(lx);
        if (a.type == TOK_ID && str_is(a, "as")) {
            Token al = lex_next(lx);
            if (al.type != TOK_ID || !al.id) {
                free(imported);
                return; /* parse pass reports */
            }
            local = xstrdup(al.id);
            free(n.id);
        } else {
            free(n.id);
            lex_unget(lx, a);
        }
        if (npend == sizeof pend / sizeof pend[0]) {
            free(imported);
            cerror(importPos, "too many imports in one clause (profile bound)");
        }
        pend[npend].imported = imported;
        pend[npend].local = local;
        npend++;
        Token sep = lex_next(lx);
        if (sep.type == TOK_COMMA) continue;
        if (sep.type == TOK_RBRACE) break;
        free(sep.id);
        return; /* parse pass reports */
    }

    Token from = lex_next(lx);
    if (from.type == TOK_ERROR) { rs->err = 1; return; }
    if (!(from.type == TOK_ID && str_is(from, "from"))) {
        free(from.id);
        return; /* parse pass reports */
    }
    Token sp = lex_next(lx);
    if (sp.type == TOK_ERROR) { rs->err = 1; return; }
    if (sp.type != TOK_STRING) return; /* parse pass reports */
    char* spec = m_str_utf8dup(sp.str);
    int idx = m_module_index_n(spec, strlen(spec));
    free(spec);
    uint32_t midx = idx >= 0 ? (uint32_t)idx : (uint32_t)-1;
    for (uint32_t i = 0; i < npend; i++) {
        rs->imports = realloc(rs->imports, sizeof(ImportRec) * (size_t)(rs->importCount + 1));
        if (!rs->imports) m_fatal("out of memory");
        rs->imports[rs->importCount++] =
            (ImportRec){pend[i].imported, pend[i].local, midx, importPos, 0};
    }
    if (defaultLocal) {
        rs->imports = realloc(rs->imports, sizeof(ImportRec) * (size_t)(rs->importCount + 1));
        if (!rs->imports) m_fatal("out of memory");
        rs->imports[rs->importCount++] =
            (ImportRec){NULL, defaultLocal, midx, importPos, 1};
    }
    free(sp.id);
    free(from.id);
}

static void scan_import_clause(Lexer* lx, RegionScan* rs, size_t importPos) {
    Token t = lex_next(lx);
    if (t.type == TOK_ERROR) { rs->err = 1; return; }
    if (t.type == TOK_LPAREN) {
        /* `await import(...)` in an initializer: a call, not a declaration.
         * The paren belongs to the enclosing region scan — it owns paren
         * balancing — so hand it back instead of eating it. */
        lex_unget(lx, t);
        return;
    }
    if (t.type == TOK_STRING) return; /* side-effect import: nothing to bind */

    if (t.type == TOK_STAR) {
        /* (the mikrosign census): `import * as ns from "node:x"`
         * binds the module's namespace object — the same object the
         * default-import form binds (esbuild preserves the shape for
         * external builtins, so the deployed bundles carry it; the
         * refusal was out-of-profile when nothing demanded it). Anything but
         * the exact `* as Local from "spec"` shape falls to the parse
         * pass's error */
        Token as = lex_next(lx);
        if (as.type == TOK_ID && str_is(as, "as")) {
            Token local = lex_next(lx);
            /* the namespace-import local name is an ordinary binding
             * identifier — `import * as from from "..."` (and `as`, and
             * `satisfies`) is legal JS esbuild minifies to; only the
             * reserved set may be excluded, never contextual keywords */
            if (local.type == TOK_ID && !is_reserved(local.id)) {
                Token fr = lex_next(lx);
                Token sp = fr.type == TOK_ID && str_is(fr, "from")
                    ? lex_next(lx) : (Token){TOK_EOF, NULL, NULL, 0, 0, 0, 0, NULL, 0, 0};
                int idx = -1;
                if (sp.type == TOK_STRING) {
                    char* specB = m_str_utf8dup(sp.str);
                    idx = m_module_index_n(specB, strlen(specB));
                    free(specB);
                }
                if (idx >= 0) {
                    uint32_t midx = (uint32_t)idx;
                    rs->imports = realloc(
                        rs->imports,
                        sizeof(ImportRec) * (size_t)(rs->importCount + 1));
                    if (!rs->imports) m_fatal("out of memory");
                    rs->imports[rs->importCount++] =
                        (ImportRec){NULL, local.id, midx, importPos, 1};
                    if (fr.id) free(fr.id);
                    if (sp.id) free(sp.id);
                    return;
                }
                if (fr.id) free(fr.id);
                if (sp.id) free(sp.id);
                free(local.id);
            } else {
                if (local.id) free(local.id);
                if (as.id) free(as.id);
            }
        } else if (as.id) {
            free(as.id);
        }
        /* not the exact legal shape: consume the clause harmlessly —
         * the parse pass reports the precise error */
        while (t.type != TOK_SEMI && t.type != TOK_EOF && t.type != TOK_ERROR) {
            t = lex_next(lx);
            if (t.id) free(t.id);
        }
        if (t.type == TOK_ERROR) rs->err = 1;
        return;
    }
    /* a default-import local name is an ordinary binding identifier —
     * `import as from "node:x"` (and `import from from ...`, `import
     * satisfies from ...`) is legal JS that esbuild emits under identifier
     * minification; only the reserved set may be excluded, never
     * contextual keywords */
    if (t.type == TOK_ID && !is_reserved(t.id)) {
        /* default import: `import Local from "s"` or
         * `import Local, { ... } from "s"` — Local binds the namespace */
        char* local = t.id; /* owned */
        Token nx = lex_next(lx);
        if (nx.type == TOK_COMMA) {
            Token lb = lex_next(lx);
            if (lb.type == TOK_LBRACE) {
                scan_named_imports(lx, rs, importPos, local);
                return;
            }
            if (lb.id) free(lb.id);
            while (lb.type != TOK_SEMI && lb.type != TOK_EOF && lb.type != TOK_ERROR) {
                lb = lex_next(lx);
                if (lb.id) free(lb.id);
            }
            free(local);
            if (lb.type == TOK_ERROR) rs->err = 1;
            return;
        }
        if (str_is(nx, "from")) {
            free(nx.id);
            Token sp = lex_next(lx);
            if (sp.type == TOK_ERROR) {
                rs->err = 1;
                if (sp.id) free(sp.id);
                free(local);
                return;
            }
            int idx = -1;
            if (sp.type == TOK_STRING) {
                char* specB = m_str_utf8dup(sp.str);
                idx = m_module_index_n(specB, strlen(specB));
                free(specB);
            }
            uint32_t midx = idx >= 0 ? (uint32_t)idx : (uint32_t)-1;
            rs->imports = realloc(rs->imports, sizeof(ImportRec) * (size_t)(rs->importCount + 1));
            if (!rs->imports) m_fatal("out of memory");
            rs->imports[rs->importCount++] =
                (ImportRec){NULL, local, midx, importPos, 1};
            if (sp.id) free(sp.id);
            return;
        }
        if (nx.id) free(nx.id);
        while (nx.type != TOK_SEMI && nx.type != TOK_EOF && nx.type != TOK_ERROR) {
            nx = lex_next(lx);
            if (nx.id) free(nx.id);
        }
        free(local);
        if (nx.type == TOK_ERROR) rs->err = 1;
        return;
    }
    if (t.type != TOK_LBRACE) {
        /* invalid import (anything but a named list): the parse pass
         * reports the error at this position */
        if (t.id) free(t.id);
        return;
    }
    scan_named_imports(lx, rs, importPos, NULL);
}

void scan_region(Lexer* lx, int depthBase, RegionScan* rs) {

    int depth = depthBase;
    int paren = 0;
    int bracket = 0;
    int canDecl = 1; /* region start is a declaration position */
    int afterDot = 0; /* member position: keywords are property names */
    /* (fuzzer seed 7): the classic-for header is the one
     * paren-nested place a var declaration is legal — `for (var k;;)`
     * records and hoists exactly like a block var. let/const stay out
     * (they own the per-iteration header scope; recording them here
     * would leak a post-loop binding node never creates) */
    int inForHeader = 0;
    /* the expression-end gate for the ASI rule below: a newline
     * before a declaration keyword re-arms the declaration position
     * only when the previous token could end a statement — after an
     * operator (`=`, `+`, `,`, `(`, `.`, ...) the expression legally
     * continues on the next line (`x =\nfunction() {}` is an assignment,
     * not a declaration). rbrace/rbracket/rparen, literals, identifiers and
     * postfix ++/-- end a statement; everything else continues one */
    int prevExprEnd = 0;
    enum { SC_MAIN, SC_DECL, SC_HEADXPR } state = SC_MAIN;
    /* the depth at which the current declaration's declarator chain
     * lives (`var` may start inside a block: spec hoisting); the
     * comma/semi arms may only fire at exactly this depth — a var's
     * initializer opens braces (`var o = { a: 1, "1": "x" }`) whose
     * commas belong to the literal, never the chain */
    int declDepth = depthBase;

    for (;;) {
        Token t = lex_next(lx);
        if (t.type == TOK_ERROR) {
            rs->err = 1; /* message already printed; stop before re-lexing
                          * the same text in the parse pass */
            return;
        }
        if (t.type == TOK_EOF) return;

        switch (t.type) {
            case TOK_LBRACE:
                depth++;
                canDecl = 1;
                prevExprEnd = 0; /* an opening brace continues the expression */
                continue;
            case TOK_RBRACE:
                depth--;
                if (depth < depthBase && paren == 0) return; /* left the region */
                canDecl = 1;
                prevExprEnd = 1; /* a closing brace ends the statement */
                continue;
            case TOK_LPAREN:
                paren++;
                canDecl = inForHeader ? 1 : 0;
                prevExprEnd = 0;
                continue;
            case TOK_RPAREN:
                paren--;
                canDecl = 0;
                if (paren == 0 && inForHeader) {
                    /* only a for-of/in header may end the head here —
                     * the SC_DECL flip belongs to the header, never to
                     * ordinary parens: `var a = f(), b = {…}` and arrow
                     * param lists close parens mid-declarator and must
                     * not end the chain (a record dropped here silently
                     * degrades the binding to a runtime ReferenceError) */
                    inForHeader = 0;
                    state = SC_MAIN;
                }
                prevExprEnd = 1;
                continue;
            case TOK_LBRACKET:
                bracket++;
                canDecl = 0;
                prevExprEnd = 0;
                continue;
            case TOK_RBRACKET:
                bracket--;
                canDecl = 0;
                prevExprEnd = 1;
                continue;
            default:
                break;
        }

        /* every non-brace token sets the declaration-position flag for the
         * next token; ';' or ':' can start a declaration position (';' after
         * a statement, ':' after a case/default label; a ':' before a decl
         * keyword can't occur in any other valid production) */
        int canDeclNow = canDecl;
        int afterDotNow = afterDot;
        afterDot = (t.type == TOK_DOT);
        canDecl = (t.type == TOK_SEMI || t.type == TOK_COLON);
        /* snapshot the gate before updating prevType — the re-arm
         * below must see the previous token */
        int exprEndLast = prevExprEnd;
        /* the update for the next token — brace tokens are handled in
         * the arms above (they continue before reaching this point) */
        switch (t.type) {
            case TOK_ID: case TOK_PNAME: case TOK_STRING: case TOK_NUMBER:
            case TOK_REGEX: case TOK_TPL_END:
            case TOK_PLUSPLUS: case TOK_MINUSMINUS:
                prevExprEnd = 1;
                break;
            default:
                prevExprEnd = 0;
        }
        /* ASI: real code omits semicolons. A declaration head
         * with a newline before it, at the region base outside any
         * bracketed context, can only sit at a statement head — the
         * expression it follows cannot legally continue with these
         * keywords — so ASI inserted a boundary there. Re-arm the
         * declaration position and end any half-scanned declaration
         * (a dropped-semicolon `let v = expr` line); both without this
         * made the recorded hoist silently vanish, degrading the
         * declaration to a discarded function expression. The re-arm
         * requires the previous token to be expression-ending — after
         * an operator the expression legally continues on the next
         * line and `function` starts a function expression (mikro used
         * to demand a declaration name and cerror). */
        if (t.nlb && exprEndLast && paren == 0 && bracket == 0 &&
            depth == depthBase &&
            t.type == TOK_ID && t.id && !t.esc &&
            (strcmp(t.id, "function") == 0 || strcmp(t.id, "class") == 0 ||
             strcmp(t.id, "let") == 0 || strcmp(t.id, "const") == 0 ||
             strcmp(t.id, "var") == 0 || strcmp(t.id, "async") == 0 ||
             strcmp(t.id, "import") == 0)) {
            canDeclNow = 1;
            state = SC_MAIN;
        }

        if (t.type == TOK_ID && afterDotNow) {
            /* a member access: `w.function`, `obj.class`, `x.async` — the
             * keyword position machinery never applies here */
            free(t.id);
            canDecl = 0;
            continue;
        }
        if (t.type == TOK_ID && !t.esc) {
            /* the classic-for head: the next '(' opens the header where
             * a var may legally fire */
            if (strcmp(t.id, "for") == 0 && state == SC_MAIN && canDeclNow) {
                inForHeader = 1;
                free(t.id);
                canDecl = 0;
                continue;
            }
            /* the str_is law at scanner level: an escaped keyword
             * (cl\u0061ss, v\u0061r, l\u0065t) is an identifier, never a
             * keyword — no dispatch arm below may fire for it; it falls
             * to the generic-id path (a property key or a binding) */
            /* import declarations: bind like hoisted functions. Only the
             * module region's bindings matter; the parse pass enforces
             * the remaining grammar and the top-level-only rule. */
            if (strcmp(t.id, "import") == 0) {
                scan_import_clause(lx, rs, t.pos);
                free(t.id);
                canDecl = 1; /* a complete statement follows */
                continue;
            }
            /* for-of/in head: `in`/`of` after the declarator chain ends
             * the declarator list — the rest of the head is an
             * expression (for-in comma sources; for-of parens) */
            if (inForHeader && paren == 1 && depth == declDepth &&
                state == SC_DECL &&
                (strcmp(t.id, "in") == 0 || strcmp(t.id, "of") == 0)) {
                state = SC_HEADXPR;
                free(t.id);
                canDecl = 0;
                continue;
            }
            /* hoist: '[async] function name(...) {...}' in declaration
             * position — an async function declaration binds exactly
             * like a plain one (it hoists with its async annotation) */
            int asyncDecl = 0;
            if (strcmp(t.id, "async") == 0) {
                Token t2 = lex_next(lx);
                /* spec: async [no LineTerminator] function — a line
                 * break after `async` means plain expression statements */
                if (!t2.nlb && t2.type == TOK_ID && strcmp(t2.id, "function") == 0) {
                    free(t2.id);
                    asyncDecl = 1;
                } else {
                    /* an async arrow / expression: binds nothing here —
                     * hand the lookahead token back so the main loop
                     * processes it (async () => … needs its '(' counted
                     * paren-balanced) */
                    free(t.id);
                    canDecl = 0;
                    lex_unget(lx, t2);
                    continue;
                }
            }

            if (state == SC_MAIN && paren == 0 && depth == depthBase && canDeclNow &&
                (strcmp(t.id, "function") == 0 || asyncDecl)) {
                Token name = lex_next(lx);
                if (name.type == TOK_STAR) {
                    if (name.id) free(name.id);
                    /* `function* name` — a real generator
                     * declaration (async flavor: the documented-out
                     * parseable shape — its yields throw the loud
                     * refusal at runtime, the bundle-gate law) */
                    name = lex_next(lx);
                }
                if (name.type != TOK_ID || !name.id) {
                    if (name.id) free(name.id);
                    cerror(t.pos, "SyntaxError: expected function name");
                }
                size_t start = t.pos;
                scan_skip_function_after_name(lx);
                rs->fns = realloc(rs->fns, sizeof(HoistRec) * (size_t)(rs->fnCount + 1));
                if (!rs->fns) m_fatal("out of memory");
                rs->fns[rs->fnCount++] = (HoistRec){name.id, start, lx->pos};
                free(t.id);
                canDecl = 1; /* a consumed declaration ends in '}' — a new
                               declaration may follow (function a(){} b...) */
                continue;
            }
            if (asyncDecl) {
                /* expression-position async function declaration: a name
                 * is required here; skip it like a function expression so
                 * the rest of the region scans correctly */
                scan_skip_function_expr(lx);
                free(t.id);
                canDecl = 0;
                continue;
            }
            /* hoist: 'class Name { … }' binds like a const let */
            if (state == SC_MAIN && paren == 0 && depth == depthBase && canDeclNow &&
                strcmp(t.id, "class") == 0) {
                Token nx = lex_next(lx);
                if (nx.type == TOK_ERROR || nx.type == TOK_EOF)
                    cerror(t.pos, "SyntaxError: class declarations require a name");
                if (nx.type != TOK_ID || !nx.id)
                    cerror(nx.pos, "SyntaxError: class declarations require a name");
                size_t nmPos = nx.pos;
                /* class declarations are mutable lexical bindings
                 * (spec: let-like, not const — `class C {} C = null`
                 * is legal) with TDZ semantics: seed M_UNINITIALIZED,
                 * throw via OP_TDZ_LOCAL until the class exists */
                scan_record_let(rs, nx.id, 0, 0, nmPos);
                scan_skip_class(lx);
                free(t.id);
                canDecl = 1; /* '}' closes a declaration unit */
                continue;
            }
            /* expression-position class: skip whole; no bindings at
             * region level (the initializer's var|let records the name).
             * A `class:` token is a property key, not a class literal —
             * and `class` not followed by a class-expression start is a
             * member key (`{ class() {} }` — node parses it as a method
             * named class) or a genuine error the parser will report;
             * either way the scan must not consume a phantom class body */
            if (strcmp(t.id, "class") == 0) {
                Token nx = lex_next(lx);
                if (nx.type == TOK_COLON) {
                    free(t.id);
                    canDecl = 1;
                    continue;
                }
                if (nx.type != TOK_ID && nx.type != TOK_LBRACE) {
                    lex_unget(lx, nx);
                    free(t.id);
                    canDecl = 0;
                    continue;
                }
                lex_unget(lx, nx);
                scan_skip_class(lx);
                free(t.id);
                canDecl = 0;
                continue;
            }
            /* expression-position function: skip [name] (params) { body }.
             * A `function:` token is a property key, not a function — and
             * `function` not followed by a function-expression start is a
             * member key (`{ function, }`, `{ [function]: 1 }`) or a
             * genuine error the parser will report; either way the scan
             * must not consume a phantom function body */
            if (strcmp(t.id, "function") == 0) {
                Token nx = lex_next(lx);
                if (nx.type == TOK_COLON) {
                    free(t.id);
                    canDecl = 1;
                    continue;
                }
                if (nx.type != TOK_ID && nx.type != TOK_STAR &&
                    nx.type != TOK_LPAREN) {
                    lex_unget(lx, nx);
                    free(t.id);
                    canDecl = 0;
                    continue;
                }
                lex_unget(lx, nx);
                scan_skip_function_expr(lx);
                free(t.id);
                canDecl = 0;
                continue;
            }
            /* declaration keywords: let/const/var — record every
             * declarator. `var` records at any block depth (spec: var
             * hoists out of blocks to the function scope); let/const
             * stay depth-locked to the region base (their own scopes).
             * The for-header arm : var at paren==1 inside a
             * classic-for header records only var */
            {
                int parenOk = (paren == 0) ||
                              (paren == 1 && inForHeader &&
                               strcmp(t.id, "var") == 0);
                if (state == SC_MAIN && parenOk && canDeclNow &&
                    (strcmp(t.id, "var") == 0 || depth == depthBase) &&
                    (strcmp(t.id, "let") == 0 || strcmp(t.id, "const") == 0 ||
                     strcmp(t.id, "var") == 0)) {
                int isConst = strcmp(t.id, "const") == 0;
                int isVar = strcmp(t.id, "var") == 0;
                free(t.id);
                Token name = lex_next(lx);
                if (name.type == TOK_ERROR || name.type == TOK_EOF)
                    cerror(name.pos, "SyntaxError: expected identifier in declaration");
                if (name.type == TOK_LBRACE || name.type == TOK_LBRACKET) {
                    /* destructuring declarator: record the pattern's leaves */
                    scan_pattern(lx, rs, isConst, isVar, name.type == TOK_LBRACE);
                    state = SC_DECL; /* initializer still follows */
                    declDepth = depth;
                    canDecl = 0;
                    continue;
                }
                if (name.type != TOK_ID || !name.id)
                    cerror(name.pos, "SyntaxError: expected identifier in declaration");
                scan_record_let(rs, name.id, isConst, isVar, name.pos);
                state = SC_DECL; /* consume initializer / further declarators */
                declDepth = depth;
                canDecl = 0;
                continue;
                } /* for-header parenOk wrapper */
            }
            free(t.id);
            canDecl = 0;
            continue;
        }
        if (state == SC_HEADXPR) {
            /* the head's right-hand side is an expression (for-in's
             * source takes Expression, comma expressions included —
             * for-of's takes AssignmentExpression): commas here are
             * expression commas, never declarator separators; nothing
             * records until the header's closing ')' restores SC_MAIN */
            if (t.type == TOK_ID) free(t.id);
            canDecl = 0;
            continue;
        }
        if (t.type == TOK_ID && t.esc) {
            /* escaped identifiers never dispatch as keywords (above);
             * they behave like generic ids — key names or bindings */
            free(t.id);
            canDecl = 0;
            continue;
        }

        if (state == SC_DECL) {
            int headerChain = (paren == 0) || (paren == 1 && inForHeader);
            if (t.type == TOK_COMMA && headerChain && bracket == 0 &&
                depth == declDepth) {
                Token name = lex_next(lx);
                if (name.type == TOK_ERROR || name.type == TOK_EOF)
                    cerror(name.pos, "SyntaxError: expected identifier after ','");
                if (name.type == TOK_LBRACE || name.type == TOK_LBRACKET) {
                    LetRec* last = rs->letCount > 0 ? &rs->lets[rs->letCount - 1] : NULL;
                    scan_pattern(lx, rs, last ? last->isConst : 0,
                                 last ? last->isVar : 0, name.type == TOK_LBRACE);
                    continue;
                }
                if (name.type != TOK_ID || !name.id)
                    cerror(name.pos, "SyntaxError: expected identifier after ','");
                LetRec* last = rs->letCount > 0 ? &rs->lets[rs->letCount - 1] : NULL;
                scan_record_let(rs, name.id, last ? last->isConst : 0,
                                last ? last->isVar : 0, name.pos);
                continue;
            }
            if (t.type == TOK_SEMI && headerChain && depth == declDepth) {
                state = SC_MAIN;
                inForHeader = 0; /* the header's vest stops at its first ';' */
            }
            continue;
        }
    }
}

/* Instantiate a hoisted function: register the FnDef, compile its body in a
 * child Compiler (upvalue resolution walks `outer`), and return the def. */
static void compile_hoisted_function(Compiler* c, size_t pos, const char* name,
                                      size_t start, size_t end);

uint32_t register_fndef(Compiler* c, const char* name) {
    Program* p = c->prog;
    p->functions = realloc(p->functions, sizeof(FnDef) * (size_t)(p->functionsCount + 1));
    if (!p->functions) m_fatal("out of memory");
    FnDef* def = &p->functions[p->functionsCount];
    memset(def, 0, sizeof *def);
    /* the UINT32_MAX sentinels are semantic ("no rest / no default /
     * no TDZ floor") — a zeroed table would silently arm a rest
     * parameter at slot 0 in every unit that never parses a param
     * list (finally wrappers, FK_INIT thunks) and shift every local
     * by one frame slot */
    def->restSlot = 0xFFFFFFFFu;
    def->firstDefault = 0xFFFFFFFFu;
    def->name = xstrdup(name);
    return p->functionsCount++;
}

/*
 * Instantiate a region: every binding the scan found comes alive here, in
 * order — lets first (pushed as undefined), then functions (OP_CLOSURE).
 * After this, every name in the region is resolvable from any nested
 * compilation, which is the JavaScript lexical model.
 */
void enter_region(Compiler* c, RegionScan* rs) {
    for (uint32_t i = 0; i < rs->letCount; i++) {
        /* spec: var-kind names redeclare legally (var+var, var+function,
         * param+var) — one binding, each textual site assigns it. This
         * covers same-region duplicates; lexical collisions still
         * hard-error below. */
        Binding* prevLet = find_binding_in_scope(c, rs->lets[i].name);
        if (prevLet && prevLet->slot == c->selfSlot) prevLet = NULL; /*
            the named-fn-expr self binding lives in the intermediate
            environment — body `let n` shadows it, never collides */
        if (prevLet) {
            if (!(rs->lets[i].isVar && prevLet->isVar && !prevLet->isConst))
                cerror(rs->lets[i].pos,
                       "SyntaxError: Identifier '%s' has already been declared",
                       rs->lets[i].name);
            continue; /* reused: no new slot; textual sites assign */
        }
        /* lexical bindings (let/const, not var) seed M_UNINITIALIZED —
         * the TDZ law: a read before the initializer runs throws the
         * ReferenceError via OP_TDZ_LOCAL; var bindings keep the
         * spec-hoisted undefined seed */
        emit(c, OP_CONST, pool_add(c,
                                   rs->lets[i].isVar ? M_UNDEFINED
                                                     : M_UNINITIALIZED), 0);
        declare_binding(c, rs->lets[i].pos, rs->lets[i].name,
                        rs->lets[i].isConst, rs->lets[i].isVar);
    }
    for (uint32_t i = 0; i < rs->importCount; i++) {
        ImportRec* r = &rs->imports[i];
        if (r->moduleIndex == (uint32_t)-1) continue; /* parse pass reports */
        emit(c, OP_LOAD_MODULE, r->moduleIndex, 0);
        if (!r->isDefault) { /* default: the namespace object itself */
            uint32_t keyPool = pool_add(c,
                m_ptr_value(m_string_new(r->imported, (uint32_t)strlen(r->imported))));
            emit(c, OP_GET_PROP, keyPool, 0);
        }
        declare_binding(c, r->pos, xstrdup(r->local), 1 /* const */, 0);
    }
    /* function declarations are var-kind too: a later one reuses the
     * binding (last closure wins, matching spec hoist order) */
    int32_t* fnTarget = NULL;
    if (rs->fnCount) {
        fnTarget = malloc(sizeof(int32_t) * rs->fnCount);
        if (!fnTarget) m_fatal("out of memory");
    }
    for (uint32_t i = 0; i < rs->fnCount; i++) {
        Binding* prevFn = find_binding_in_scope(c, rs->fns[i].name);
        if (prevFn && prevFn->slot == c->selfSlot) prevFn = NULL; /*
            the intermediate environment never collides either */
        if (prevFn) {
            if (!(prevFn->isVar && !prevFn->isConst))
                cerror(rs->fns[i].start,
                       "SyntaxError: Identifier '%s' has already been declared",
                       rs->fns[i].name);
            fnTarget[i] = (int32_t)prevFn->slot; /* reuse the earlier slot */
        } else {
            declare_binding(c, rs->fns[i].start, rs->fns[i].name, 0, 1);
            fnTarget[i] = -1; /* fresh: the closure push occupies the slot */
        }
    }

    for (uint32_t i = 0; i < rs->fnCount; i++) {
        uint32_t fnIdx = register_fndef(c, rs->fns[i].name);
        compile_hoisted_function(c, rs->fns[i].start, rs->fns[i].name,
                                 rs->fns[i].start, rs->fns[i].end);
        FnDef* def = &c->prog->functions[fnIdx]; /* fresh: array moved during compile */
        emit(c, OP_CLOSURE, fnIdx, def->nUp);
        if (fnTarget[i] >= 0) {
            /* reused binding: store the closure into the earlier slot */
            emit(c, OP_SET_LOCAL, (uint32_t)fnTarget[i], 0);
            emit(c, OP_POP, 0, 0);
        }
    }
    free(fnTarget);
}

/* Body compilation is a fresh Compiler over the same source, with its own
 * Program unit (code+pool). Params become the function's slots 0.. in order. */
static void compile_hoisted_function(Compiler* c, size_t pos, const char* name,
                                      size_t start, size_t end) {
    uint32_t fnIdx = c->prog->functionsCount - 1;

    Compiler f = {0}; f.restSlot = 0xFFFFFFFFu; f.selfSlot = 0xFFFFFFFFu; f.paramTdzFloor = 0xFFFFFFFFu;
    f.firstDefault = 0xFFFFFFFFu;
    f.privTable = c->privTable;
    f.prog = c->prog;
    f.enclosing = c;
    f.isFunction = 1;
    f.homeInstSlot = -1;
    f.homeClsSlot = -1;
    f.superHome = 0; /* plain function: no home in any world */
    f.defIdx = fnIdx;
    f.unit = calloc(1, sizeof(Program));
    if (!f.unit) m_fatal("out of memory");
    lex_init(&f.lx, c->lx.src, end);
    f.lx.pos = start;

    /* header: '[async] [*] function' name '(' params ')' — defaults
     * compile as an entry prelude, shared with arrows/methods/fn-exprs
     * via parse_params */
    int isAsyncHoisted = 0;
    Token kw = adv(&f);
    if (str_is(kw, "async")) {
        isAsyncHoisted = 1;
        free(kw.id);
        kw = adv(&f);
    }
    if (kw.type != TOK_ID || strcmp(kw.id, "function") != 0)
        cerror(kw.pos, "internal: hoist desync on 'function'");
    free(kw.id);
    if (tok(&f, 0).type == TOK_STAR) {
        /* both flavors are real — sync and async. The
         * asyncgen body carries isAsync and isGenerator; its awaits
         * suspend through the machinery and its yields hand
         * the request-queue's head promise its {value, done} */
        adv(&f); /* '*' */
        f.prog->functions[fnIdx].isGenerator = 1;
        f.isGenerator = 1;
    }
    if (isAsyncHoisted) {
        f.prog->functions[fnIdx].isAsync = 1;
        f.isAsync = 1;
    }
    Token nm = adv(&f);
    if (nm.type != TOK_ID || strcmp(nm.id, name) != 0)
        cerror(nm.pos, "internal: hoist desync on function name");
    free(nm.id);

    uint32_t nparams = parse_params(&f); f.unitNparams = nparams;
    declare_binding(&f, f.lx.pos, xstrdup("arguments"), 0, 1);
    f.prog->functions[f.defIdx].hasArgsSlot = 1;
    flush_param_preludes(&f);
    if (f.isGenerator) emit(&f, OP_GEN_PSTART, 0, 0);
    reserve_home_locals(&f, f.lx.pos); /*  homes */

    Token lb = adv(&f);
    if (lb.type != TOK_LBRACE) cerror(lb.pos, "expected '{' to open function body");

    f.prog->functions[fnIdx].restSlot = f.restSlot;
    f.prog->functions[fnIdx].firstDefault = f.firstDefault;
    f.prog->functions[fnIdx].nparams = fixed_nparams(nparams, f.restSlot);

    /* the function body is a region: its lets and nested function
     * declarations exist before its statements parse */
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

    /* implicit `return undefined` */
    emit(&f, OP_CONST, pool_add(&f, M_UNDEFINED), 0);
    emit(&f, OP_RETURN, 0, 0);

    c->prog->functions[fnIdx].code = f.unit;
    /* hoisted declarations span [start-of-'async'/'function',
     * past the closing brace] */
    c->prog->functions[fnIdx].spanStart = (uint32_t)start;
    c->prog->functions[fnIdx].spanEnd = (uint32_t)f.lastConsumed;
    (void)pos;
}

