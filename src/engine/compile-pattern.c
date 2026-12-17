/*
 * compile-pattern.c — the destructuring-pattern tier.
 *
 * The pattern parser (parse_pattern_build + the PNode tree), the
 * pattern emitter (emit_pattern, object and array flavors, defaults
 * and rest elements), the assignment-position patterns (the cover
 * grammar, through pattern_assign_*), the hidden temp-binding mint,
 * and the default-expression skip machinery shared with parameter
 * lists. See compile-internal.h for the shared implementation face.
 * The corpus byte-diff pins behavior.
 */
#include "compile-internal.h"
#include "lex.h"

char* hidden_name(void) {
    static uint32_t counter = 0;
    char buf[16];
    int n = snprintf(buf, sizeof buf, "\x01h%u", counter++);
    if (n < 0) m_fatal("snprintf");
    char* s = malloc((size_t)n + 1);
    if (!s) m_fatal("out of memory");
    memcpy(s, buf, (size_t)n + 1);
    return s;
}

/* — destructuring patterns (parser side) —
 *
 * parse_pattern_build consumes the pattern tokens and returns a node tree
 * (keys / indexes / leaf names); default expressions are not compiled
 * there — their source offsets are recorded and compiled at emit time via
 * a child lexer, so a default's side effects run at its own leaf, after
 * the initializer, exactly in source order:
 * const { a = sideA(), b } = sideB(); sideB first, then sideA
 * If the pattern compiled inline while parsing, defaults would emit (and
 * run) before the initializer — a silent semantic reorder; this avoids it.
 * The scanner's scan_pattern records the same declarations for prescan.
 */

#define PATTERN_MAX_DEPTH 32


static PNode* pnode_new(size_t pos) {
    PNode* n = calloc(1, sizeof(PNode));
    if (!n) m_fatal("out of memory");
    n->pos = pos;
    n->bslot = UINT32_MAX; /* unresolved: collect hasn't decided a slot yet */
    return n;
}

void pnode_free(PNode* n) {
    while (n) {
        PNode* next = n->next;
        pnode_free(n->child);
        free(n->name);
        free(n->key);
        free(n);
        n = next;
    }
}

/* skip the (already recorded) tokens of a default expression, balanced,
 * stopping before a pattern-level ',' or the pattern's closer */
void skip_default_tokens_impl(Compiler* c, int stopSemi, int stopParen) {
    int depth = 0;
    for (;;) {
        Token t = tok(c, 0);
        if (t.type == TOK_ERROR) exit(1);
        if (t.type == TOK_EOF) cerror(t.pos, "SyntaxError: unterminated pattern");
        if (depth == 0 && (t.type == TOK_COMMA || t.type == TOK_RBRACE ||
                           t.type == TOK_RBRACKET ||
                           (stopSemi && t.type == TOK_SEMI) ||
                           (stopParen && t.type == TOK_RPAREN)))
            return; /* the caller's loop consumes the terminator */
        Token x = adv(c);
        if (x.id) free(x.id);
        if (t.type == TOK_LPAREN || t.type == TOK_LBRACKET || t.type == TOK_LBRACE)
            depth++;
        else if (t.type == TOK_RPAREN || t.type == TOK_RBRACKET ||
                 t.type == TOK_RBRACE)
            depth--;
    }
}

void skip_default_tokens(Compiler* c) {
    /* pattern defaults end at a level-0 ',' or the pattern's closer; a
     * ';' cannot occur inside one (class-field inits use the impl variant) */
    skip_default_tokens_impl(c, 0, 0);
}

/* parameter-list defaults end at a level-0 ',' or the ')' */
void skip_default_tokens_param(Compiler* c) {
    skip_default_tokens_impl(c, 1, 1);
}

/* build a pattern tree. The opener was consumed by the caller (or by the
 * recursion below); flavor: 1 = object, 0 = array */
PNode* parse_pattern_build(Compiler* c, int isObj, int depth) {
    if (depth > PATTERN_MAX_DEPTH)
        cerror(tok(c, 0).pos, "SyntaxError: pattern nesting too deep (profile bound)");
    PNode* root = pnode_new(tok(c, 0).pos);
    root->isPattern = 1;
    root->isObject = isObj;
    PNode** tail = &root->child;
    uint32_t idx = 0; /* array element position = commas seen so far */

    for (;;) {
        Token t = tok(c, 0);
        if (t.type == TOK_ERROR) exit(1);
        if (t.type == TOK_EOF) cerror(t.pos, "SyntaxError: unterminated pattern");

        if (isObj && t.type == TOK_RBRACE) { adv(c); break; }
        if (!isObj && t.type == TOK_RBRACKET) { adv(c); break; }
        if (t.type == TOK_COMMA) {
            if (!isObj) idx++; /* a separator advances the next element's
                                 position; elisions are the empty spots */
            adv(c);
            /* a pattern's closer is always consumed by this builder —
             * the caller's `sep` discipline expects the pattern fully
             * eaten. The trailing-comma breaks once left the closer
             * for the caller and every param-position pattern with a
             * trailing comma or an elision-only tail died at the
             * caller's "expected ',' or ')'" (the t262 destructuring
             * rows pin it; `[,a]` never noticed — its closer rode
             * the normal arm) */
            if (isObj && tok(c, 0).type == TOK_RBRACE) { adv(c); break; }
            if (!isObj && tok(c, 0).type == TOK_RBRACKET) { adv(c); break; }
            continue;
        }

        PNode* n = pnode_new(t.pos);
        *tail = n;
        tail = &n->next;

        if (t.type == TOK_ELLIPSIS) {
            adv(c);
            Token name = tok(c, 0);
            if (name.type != TOK_ID || !name.id)
                cerror(name.pos, "SyntaxError: rest destructuring targets beyond a "
                         "plain name are not in the Mikro profile "
                         "(await the pattern-targets tier)");
            {
                Token pk2 = tok(c, 1);
                if (pk2.type == TOK_DOT || pk2.type == TOK_LBRACKET)
                    cerror(pk2.pos, "SyntaxError: %s", PATTERN_MEMBER_MSG);
            }
            if (is_reserved(name.id))
                cerror(name.pos, "SyntaxError: '%s' is reserved", name.id);
            n->isRest = 1;
            n->index = idx; /* rest collects from here */
            n->name = xstrdup(name.id);
            n->namePos = name.pos;
            adv(c); /* the binding name */
            Token nx = tok(c, 0);
            if (nx.type != (isObj ? TOK_RBRACE : TOK_RBRACKET))
                cerror(nx.pos, "SyntaxError: rest must be the final pattern element");
            continue; /* the closer ends the loop next iteration */
        }

        if (isObj) {
            if (t.type != TOK_ID && t.type != TOK_STRING && t.type != TOK_NUMBER) {
                /* a `[` key is a computed key — the out-of-profile refusal
                 * (the asyncgen destructuring shape). NOTE the braces: the
                 * first cut's unbraced `if (A) if (B) X; Y;` ran Y —
                 * the generic refusal — unconditionally, refusing every
                 * object pattern at parse time; the dangling-ladder
                 * the dangling-ladder trap */
                if (t.type == TOK_LBRACKET)
                    cerror(t.pos, "SyntaxError: computed keys in "
                           "destructuring patterns are not in the Mikro "
                           "profile (await the pattern-computed-keys "
                           "tier)");
                cerror(t.pos, "SyntaxError: expected property key in pattern");
            }
            if (t.type == TOK_STRING) {
                n->key = m_str_utf8dup(t.str);
            } else if (t.type == TOK_NUMBER) {
                MString* s = m_number_string(m_as_double(t.num));
                n->key = m_str_utf8dup(s);
            } else {
                n->key = xstrdup(t.id);
            }
            adv(c);
            Token nx = tok(c, 0);
            if (nx.type == TOK_COLON) {
                adv(c);
                Token tgt = tok(c, 0);
                if (tgt.type == TOK_LBRACE || tgt.type == TOK_LBRACKET) {
                    if (member_after_literal(c, tgt.pos, tgt.type))
                        cerror(tgt.pos, "SyntaxError: %s", PATTERN_MEMBER_MSG);
                    adv(c);
                    PNode* inner = parse_pattern_build(c, tgt.type == TOK_LBRACE, depth + 1);
                    n->isPattern = 1;
                    n->isObject = inner->isObject;
                    n->child = inner->child;
                    n->arrayLen = inner->arrayLen;
                    free(inner); /* wrapper is re-homed by the child steal */
                } else if (tgt.type == TOK_ID) {
                    Token pk2 = tok(c, 1);
                    if (pk2.type == TOK_DOT || pk2.type == TOK_LBRACKET)
                        cerror(pk2.pos, "SyntaxError: %s", PATTERN_MEMBER_MSG);
                    if (is_reserved(tgt.id))
                        cerror(tgt.pos, "SyntaxError: '%s' is reserved", tgt.id);
                    n->name = xstrdup(tgt.id);
                    n->namePos = tgt.pos;
                    adv(c);
                } else {
                    cerror(tgt.pos, "SyntaxError: expected binding name in pattern");
                }
            } else {
                /* shorthand: the key itself binds */
                if (t.type != TOK_ID)
                    cerror(t.pos, "SyntaxError: expected identifier to bind");
                if (is_reserved(t.id))
                    cerror(t.pos, "SyntaxError: '%s' is reserved", t.id);
                n->name = xstrdup(t.id);
                n->namePos = t.pos;
            }
            if (tok(c, 0).type == TOK_ASSIGN) {
                adv(c);
                n->defaultPos = tok(c, 0).pos;
                skip_default_tokens(c);
            }
            continue;
        }

        /* array element */
        if (t.type == TOK_LBRACE || t.type == TOK_LBRACKET) {
            if (member_after_literal(c, t.pos, t.type))
                cerror(t.pos, "SyntaxError: %s", PATTERN_MEMBER_MSG);
            adv(c);
            PNode* inner = parse_pattern_build(c, t.type == TOK_LBRACE, depth + 1);
            n->isPattern = 1;
            n->isObject = inner->isObject;
            n->child = inner->child;
            n->arrayLen = inner->arrayLen;
            free(inner); /* wrapper is re-homed by the child steal */
            n->index = idx; /* separators advance idx; elements just read it */
            if (tok(c, 0).type == TOK_ASSIGN) {
                adv(c);
                n->defaultPos = tok(c, 0).pos;
                skip_default_tokens(c);
            }
            continue;
        }
        if (t.type == TOK_ID) {
            {
                Token pk = tok(c, 1);
                if (pk.type == TOK_DOT || pk.type == TOK_LBRACKET)
                    /* the loud refusal of member-target patterns */
                    cerror(pk.pos, "SyntaxError: %s", PATTERN_MEMBER_MSG);
            }
            if (is_reserved(t.id))
                cerror(t.pos, "SyntaxError: '%s' is reserved", t.id);
            n->name = xstrdup(t.id);
            n->namePos = t.pos;
            n->index = idx; /* separators advance idx; elements just read it */
            adv(c);
            if (tok(c, 0).type == TOK_ASSIGN) {
                adv(c);
                n->defaultPos = tok(c, 0).pos;
                skip_default_tokens(c);
            }
            continue;
        }
        cerror(t.pos, "SyntaxError: expected binding in array pattern");
    }
    if (!root->isObject) root->arrayLen = idx;
#ifdef MIKRO_DEBUG_PATTERNS
    fprintf(stderr, "[dstr] array root pos=%zu arrayLen=%u children=%d\n",
            root->pos, root->arrayLen, root->child != NULL);
#endif
    return root;
}

static void collect_pattern_leaves(Compiler* c, PNode* root, int isConst,
                                   int isVarDecl, uint32_t srcSlot) {
    for (PNode* n = root->child; n; n = n->next) {
        if (n->isPattern) {
            collect_pattern_leaves(c, n, isConst, isVarDecl, srcSlot);
            continue;
        }
        if (n->bslot != UINT32_MAX) continue; /* resolved by an earlier
                                                 collect pass (nested trees
                                                 are visited once, top-down) */
        Binding* b = find_binding_in_scope(c, n->name);
        if (b) {
            /* var-kind: redeclaration is legal (var+var) and reuses the
             * slot — `for (var [x, x] of ...)` binds both leaves to the
             * same variable, last write wins */
            if (!isVarDecl && b->slot > srcSlot)
                cerror(n->namePos, "SyntaxError: Identifier '%s' has already "
                                   "been declared", n->name);
            n->predeclared = 0;
            n->bslot = b->slot;
        } else {
            emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
            declare_binding(c, n->namePos, n->name, isConst, 0); /* takes ownership */
            n->name = NULL;
            n->predeclared = 1;
            n->bslot = c->locals[c->localCount - 1].slot;
        }
    }
}

/* emit the reads/defaults/bindings for a pattern against the source value
 * on top of the stack. The hidden source slot is removed at the end
 * (OP_DROP_SLOT shifts the leaf values and any open cells down with it —
 * captures stay live, unlike a close-and-snapshot). */
/* drop slot `slot`: remove its stack slot, shift the locals above down,
 * relocate open cells, fix the binding records (the {hidden_name}
 * twin of OP_DROP_SLOT's VM arm, split so both tiers share the loop
 * shape the single-slot version had) */
static void drop_local_record(Compiler* c, uint32_t slot) {
    emit(c, OP_DROP_SLOT, slot, 0);
    free(c->locals[slot].name);
    for (uint32_t i = slot + 1; i < c->localCount; i++) {
        c->locals[i - 1] = c->locals[i];
        c->locals[i - 1].slot--;
    }
    c->localCount--;
}

void emit_pattern(Compiler* c, PNode* root, int isConst,
                        int isVarDecl) {
    declare_binding(c, root->pos, hidden_name(), 1, 0); /* value = its slot */
    uint32_t srcSlot = c->localCount - 1;
    collect_pattern_leaves(c, root, isConst, isVarDecl, srcSlot);

    int isArrayPattern = !root->isObject;
    int iterSlot = -1, idxSlot = -1;
    uint32_t abruptHandler = 0;
    if (isArrayPattern) {
        /* the iterator state pair: minted below by
         * OP_FOR_OPEN — M_UNDEFINED for the fast containers (array,
         * string, Set/Map, buffer, the arguments cube — flat lens),
         * the live iterator otherwise. The index lens trails one slot
         * behind it. */
        emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
        declare_binding(c, root->pos, hidden_name(), 1, 0);
        iterSlot = (int)c->localCount - 1;
        if (c->patCloseCount >= 8)
            m_fatal("pattern nesting too deep (profile bound)");
        c->patCloseSlots[c->patCloseCount] = (int32_t)iterSlot;
        c->patCloseSeq[c->patCloseCount] = c->seqCounter++;
        c->patCloseCount++;
        emit(c, OP_CONST, pool_add(c, m_number_value(0.0)), 0);
        declare_binding(c, root->pos, hidden_name(), 1, 0);
        idxSlot = (int)c->localCount - 1;
        /* the abrupt tier (spec: abrupt anywhere in pattern evaluation
         * closes the freshly minted iterator with the throw completion).
         * The mint itself precedes the handler — a mint failure holds
         * no iterator, so close would be spurious. */
        abruptHandler = (uint32_t)emit(c, OP_PUSH_HANDLER, 0, 0);
        emit(c, OP_FOR_OPEN, srcSlot, (uint32_t)iterSlot);
    } else {
        /* spec RequireObjectCoercible — before any Get on the source */
        emit(c, OP_GET_LOCAL, srcSlot, 0);
        emit(c, OP_REQ_OBJ, 0, 0);
        emit(c, OP_POP, 0, 0);
    }

    /* the element cursor: the pattern walks elements in source order, so
     * holes are the gaps between the recorded descriptor indices — each
     * gap steps the iterator without binding (spec: an elision consumes
     * exactly one iterator step and no binding) */
    uint32_t cursor = 0;
    for (PNode* n = root->child; n; n = n->next) {
        if (n->isRest) {
            if (root->isObject) {
                MArray* exclude = m_array_new();
                for (PNode* k = root->child; k; k = k->next) {
                    if (k->isRest || !k->key) continue;
                    m_array_set(exclude, exclude->len,
                                m_ptr_value(m_string_new(k->key, (uint32_t)strlen(k->key))));
                }
                uint32_t exPool = pool_add(c, m_arr_value(exclude));
                emit(c, OP_GET_LOCAL, srcSlot, 0);
                emit(c, OP_CONST, exPool, 0);
                emit(c, OP_OBJ_REST, 0, 0);
            } else {
                /* the drain : step any pending elisions, then
                 * drain from the cursor position, collect */
                uint32_t skip = n->index > cursor ? n->index - cursor : 0;
                for (uint32_t s = 0; s < skip; s++) {
                    emit(c, OP_FOR_ELEM, srcSlot, (uint32_t)idxSlot);
                    emit(c, OP_ITER_ELEM, (uint32_t)iterSlot, (uint32_t)idxSlot);
                    emit(c, OP_POP, 0, 0);
                    emit(c, OP_FOR_STEP, srcSlot, (uint32_t)idxSlot);
                }
                cursor = n->index + 1;
                emit(c, OP_GET_LOCAL, srcSlot, 0);
                emit(c, OP_PAT_REST, (uint32_t)iterSlot, (uint32_t)idxSlot);
            }
        } else if (n->isPattern) {
            if (root->isObject) {
                emit(c, OP_GET_LOCAL, srcSlot, 0);
                emit(c, OP_GET_PROP,
                     pool_add(c, m_ptr_value(m_string_new(n->key, (uint32_t)strlen(n->key)))), 0);
            } else {
                uint32_t skip = n->index > cursor ? n->index - cursor : 0;
                for (uint32_t s = 0; s < skip; s++) {
                    emit(c, OP_FOR_ELEM, srcSlot, (uint32_t)idxSlot);
                    emit(c, OP_ITER_ELEM, (uint32_t)iterSlot, (uint32_t)idxSlot);
                    emit(c, OP_POP, 0, 0);
                    emit(c, OP_FOR_STEP, srcSlot, (uint32_t)idxSlot);
                }
                emit(c, OP_FOR_ELEM, srcSlot, (uint32_t)idxSlot);
                emit(c, OP_ITER_ELEM, (uint32_t)iterSlot, (uint32_t)idxSlot);
                emit(c, OP_ITER_STEP_UNDEF, 0, 0);
                emit(c, OP_FOR_STEP, srcSlot, (uint32_t)idxSlot);
                cursor = n->index + 1;
            }
            if (n->defaultPos) {
                /* a nested pattern's default fires on an undefined
                 * source, the leaf law exactly: `[[a]=[1]] over an
                 * absent element` and `{w:{x}={x:4}} over w:undefined`
                 * replace the sub-value whole before the recursion
                 * reads into it. The assignment-position walker has
                 * had the dance from the start; this declaration/
                 * param arm never did. */
                emit(c, OP_DUP, 0, 0);
                emit(c, OP_IS_UNDEF, 0, 0);
                uint32_t j = emit(c, OP_JMP_IF_FALSE, 0, 0);
                emit(c, OP_POP, 0, 0);
                compile_default_expr(c, n->defaultPos);
                patch_jump(c, j);
            }
            emit_pattern(c, n, isConst, isVarDecl); /* sub-value on stack; manages itself */
            continue;
        } else {
            /* leaf */
            if (root->isObject) {
                emit(c, OP_GET_LOCAL, srcSlot, 0);
                emit(c, OP_GET_PROP,
                     pool_add(c, m_ptr_value(m_string_new(n->key, (uint32_t)strlen(n->key)))), 0);
            } else {
                uint32_t skip = n->index > cursor ? n->index - cursor : 0;
                for (uint32_t s = 0; s < skip; s++) {
                    emit(c, OP_FOR_ELEM, srcSlot, (uint32_t)idxSlot);
                    emit(c, OP_ITER_ELEM, (uint32_t)iterSlot, (uint32_t)idxSlot);
                    emit(c, OP_POP, 0, 0);
                    emit(c, OP_FOR_STEP, srcSlot, (uint32_t)idxSlot);
                }
                emit(c, OP_FOR_ELEM, srcSlot, (uint32_t)idxSlot);
                emit(c, OP_ITER_ELEM, (uint32_t)iterSlot, (uint32_t)idxSlot);
                emit(c, OP_ITER_STEP_UNDEF, 0, 0);
                emit(c, OP_FOR_STEP, srcSlot, (uint32_t)idxSlot);
                cursor = n->index + 1;
            }
            if (n->defaultPos) {
                emit(c, OP_DUP, 0, 0);
                emit(c, OP_IS_UNDEF, 0, 0);
                uint32_t j = emit(c, OP_JMP_IF_FALSE, 0, 0);
                emit(c, OP_POP, 0, 0);
                compile_default_expr(c, n->defaultPos);
                /* spec NamedEvaluation (SetFunctionName): an anonymous
                 * function definition bound by the default takes the
                 * binding's name — fires only on the default-ran path,
                 * value on top. For declaration leaves n->name was
                 * consumed by the collect pass — the binding record
                 * holds it */
                if (is_anonymous_fn_def_at(c, n->defaultPos)) {
                    Binding* bnd = &c->locals[n->bslot];
                    if (bnd && bnd->name)
                        emit_infer_fn_name_top(c, n->defaultPos,
                                               bnd->name, UINT32_MAX);
                }
                patch_jump(c, j);
            }
        }
        /* bind the leaf value on top of the stack to its slot */
        emit(c, OP_SET_LOCAL, n->bslot, 0);
        emit(c, OP_POP, 0, 0);
    }

    /* spec: on normal completion of a pattern with no rest element,
     * IteratorClose the iterator with the normal completion — an
     * iterator that still has items never leaks its return() un-run */
    int hasRest = 0;
    for (PNode* n = root->child; n; n = n->next)
        if (n->isRest) hasRest = 1;

    /* trailing elisions: positions past the last leaf still step the
     * iterator per the commas-not-elements law */
#ifdef MIKRO_DEBUG_PATTERNS
    fprintf(stderr, "[dstr] trailing-elision isArrayPattern=%d hasRest=%d cursor=%u arrayLen=%u\n",
            isArrayPattern, hasRest, cursor, root->arrayLen);
#endif
    if (isArrayPattern && !hasRest) {
        for (uint32_t i = cursor; i < root->arrayLen; i++) {
            emit(c, OP_FOR_ELEM, (uint32_t)srcSlot, (uint32_t)idxSlot);
            emit(c, OP_ITER_ELEM, (uint32_t)iterSlot, (uint32_t)idxSlot);
            emit(c, OP_POP, 0, 0);
            emit(c, OP_FOR_STEP, (uint32_t)srcSlot, (uint32_t)idxSlot);
        }
        cursor = root->arrayLen;
    }

    /* close the freshly minted iterator on abrupt completions only
     * (the normal path flows straight through) */
    if (isArrayPattern) {
        emit(c, OP_POP_HANDLER, 0, 0);
        uint32_t jOver = emit(c, OP_JMP, 0, 0);
        patch_at(c, abruptHandler, c->unit->codeCount);
        /* IteratorStep-abrupt (the next() call or the result read
         * abrupts) latched [[done]] — no close for this record */
        uint32_t overAbrClose = emit(c, OP_JMP_IF_DONE, 0, (uint32_t)idxSlot);
        emit(c, OP_ITER_CLOSE, (uint32_t)iterSlot, 1); /* throw completion */
        emit(c, OP_ITER_CLOSE_END, 0, 1);
        patch_at(c, overAbrClose, c->unit->codeCount);
        emit(c, OP_THROW, 0, 0);
        patch_jump(c, jOver);
        if (!hasRest) {
            uint32_t overClose = emit(c, OP_JMP_IF_DONE, 0, (uint32_t)idxSlot);
            emit(c, OP_ITER_CLOSE, (uint32_t)iterSlot, 0); /* normal completion */
            emit(c, OP_ITER_CLOSE_END, 0, 0);
            patch_at(c, overClose, c->unit->codeCount);
        }
    }

    /* remove the hidden source and protocol slots: shift the values
     * above them down and relocate open cells; fix the binding
     * records to match (newest hidden slot first) */
    if (idxSlot >= 0) drop_local_record(c, (uint32_t)idxSlot);
    if (iterSlot >= 0) {
        c->patCloseCount--; /* the walk's own close is emitted */
        drop_local_record(c, (uint32_t)iterSlot);
    }
    drop_local_record(c, srcSlot);
}

/* — assignment-position patterns (the cover grammar) —
 *
 * Unlike emit_pattern (declarations bind fresh slots), the leaves of
 * `({a} = v)` store through — existing local/upvalue bindings, or
 * SET_GLOBAL_DYNAMIC whose strict-module put throws the ReferenceError
 * for undeclared names, mirroring the plain `x = v` arm.
 *
 * protocol: no hidden slots. The RHS value stays on the stack the
 * whole time and every read takes a copy (OP_DUP); nesting recurses on
 * the copy and pops it; the two rest forms use a single OP_SWAP to
 * pair [source, exclude] for OP_OBJ_REST. Because the expression never
 * changes the stack depth, the arm is safe mid-accumulation (call
 * arguments, operands, chains) where a hidden slot would clobber the
 * transients below. The RHS value remaining on the stack is the whole
 * expression's value, per spec. */
static void pattern_assign_leaf_store(Compiler* c, PNode* n) {
    Binding* b = find_binding(c, n->name);
    if (b && b->isConst && b->isClassName) {
        /* engine-minted class-name binding: runtime TypeError */
        uint32_t pn = pool_add(c, m_ptr_value(m_string_new(
            n->name, (uint32_t)strlen(n->name))));
        emit(c, OP_CONST_ASSIGN_THROW, pn, 0);
        return;
    }
    if (b && b->isConst)
        /* the law: const writes are a loud compile-time
         * TypeError in this profile, same as the plain target arm */
        cerror(n->namePos, "TypeError: Assignment to constant variable '%s'",
               n->name);
    if (!b) {
        int cq = const_through_chain(c, n->name);
        if (cq == 1)
            /* an outer const through the chain: the same loud refusal */
            cerror(n->namePos, "TypeError: Assignment to constant variable '%s'",
                   n->name);
        if (cq == 2) {
            /* an outer engine-minted class-name binding: the PutValue
             * throws at runtime, spec order */
            uint32_t pn = pool_add(c, m_ptr_value(m_string_new(
                n->name, (uint32_t)strlen(n->name))));
            emit(c, OP_CONST_ASSIGN_THROW, pn, 0);
            return;
        }
    }
    if (b) {
        emit(c, OP_SET_LOCAL, b->slot, 0);
    } else {
        int up = resolve_upvalue(c, n->name);
        if (up >= 0) {
            emit(c, OP_SET_UPVALUE, (uint32_t)up, 0);
        } else {
            /* strict put: the store itself throws (mirror of the plain
             * undeclared-assignment arm) */
            uint32_t dynName = pool_add(c, m_ptr_value(m_string_new(
                n->name, (uint32_t)strlen(n->name))));
            emit(c, OP_SET_GLOBAL_DYNAMIC, dynName, 0);
        }
    }
    emit(c, OP_POP, 0, 0); /* [value, leaf] -> [value] */
}

/* [.., value] -> [.., value] */
void pattern_assign_walk(Compiler* c, PNode* root, int topLevel) {
#ifdef MIKRO_DEBUG_PATTERNS
    fprintf(stderr, "[dstr] walk entry pos=%zu isObject=%d arrayLen=%u children=%d\n",
            root->pos, root->isObject, root->arrayLen, root->child != NULL);
#endif
    int isArrayPattern = !root->isObject;
    /* the parked RHS is the hidden source slot (a free alias of the
     * temp) — declared for both roots so the sp-1 == localCount
     * invariant holds at every nested walk entry */
    declare_binding(c, root->pos, hidden_name(), 1, 0);
    int srcSlot = (int)c->localCount - 1;
    int iterSlot = -1, idxSlot = -1;
    uint32_t abruptHandler = 0;
    if (isArrayPattern) {
        emit(c, OP_CONST, pool_add(c, M_UNDEFINED), 0);
        declare_binding(c, root->pos, hidden_name(), 1, 0);
        iterSlot = (int)c->localCount - 1;
        if (c->patCloseCount >= 8)
            m_fatal("pattern nesting too deep (profile bound)");
        c->patCloseSlots[c->patCloseCount] = (int32_t)iterSlot;
        c->patCloseSeq[c->patCloseCount] = c->seqCounter++;
        c->patCloseCount++;
        emit(c, OP_CONST, pool_add(c, m_number_value(0.0)), 0);
        declare_binding(c, root->pos, hidden_name(), 1, 0);
        idxSlot = (int)c->localCount - 1;
        abruptHandler = (uint32_t)emit(c, OP_PUSH_HANDLER, 0, 0);
        emit(c, OP_FOR_OPEN, (uint32_t)srcSlot, (uint32_t)iterSlot);
    } else {
        /* spec RequireObjectCoercible — before any Get on the source */
        emit(c, OP_REQ_OBJ, 0, 0); /* peeks the parked rhs */
    }

    uint32_t cursor = 0;
    for (PNode* n = root->child; n; n = n->next) {
        if (n->isRest) {
            if (root->isObject) {
                MArray* exclude = m_array_new();
                for (PNode* k = root->child; k; k = k->next) {
                    if (k->isRest || !k->key) continue;
                    m_array_set(exclude, exclude->len,
                                m_ptr_value(m_string_new(k->key, (uint32_t)strlen(k->key))));
                }
                uint32_t exPool = pool_add(c, m_arr_value(exclude));
                emit(c, OP_DUP, 0, 0);             /* [v, v] */
                emit(c, OP_CONST, exPool, 0);      /* [v, v, excl] */
                emit(c, OP_OBJ_REST, 0, 0);        /* [v, rest] */
            } else {
                /* the drain : step any pending elisions, then
                 * drain from the cursor position, collect */
                uint32_t skip = n->index > cursor ? n->index - cursor : 0;
                for (uint32_t s = 0; s < skip; s++) {
                    emit(c, OP_FOR_ELEM, (uint32_t)srcSlot, (uint32_t)idxSlot);
                    emit(c, OP_ITER_ELEM, (uint32_t)iterSlot, (uint32_t)idxSlot);
                    emit(c, OP_POP, 0, 0);
                    emit(c, OP_FOR_STEP, (uint32_t)srcSlot, (uint32_t)idxSlot);
                }
                cursor = n->index + 1;
                emit(c, OP_GET_LOCAL, (uint32_t)srcSlot, 0);
                emit(c, OP_PAT_REST, (uint32_t)iterSlot, (uint32_t)idxSlot);
            }
        } else if (n->isPattern) {
            /* nested: read a copy of the sub-value, walk it, drop it */
            if (root->isObject) emit(c, OP_DUP, 0, 0);
            if (root->isObject) {
                emit(c, OP_GET_PROP,
                     pool_add(c, m_ptr_value(m_string_new(
                         n->key, (uint32_t)strlen(n->key)))), 0);
            } else {
                uint32_t skip = n->index > cursor ? n->index - cursor : 0;
                for (uint32_t s = 0; s < skip; s++) {
                    emit(c, OP_FOR_ELEM, (uint32_t)srcSlot, (uint32_t)idxSlot);
                    emit(c, OP_ITER_ELEM, (uint32_t)iterSlot, (uint32_t)idxSlot);
                    emit(c, OP_POP, 0, 0);
                    emit(c, OP_FOR_STEP, (uint32_t)srcSlot, (uint32_t)idxSlot);
                }
                emit(c, OP_FOR_ELEM, (uint32_t)srcSlot, (uint32_t)idxSlot);
                emit(c, OP_ITER_ELEM, (uint32_t)iterSlot, (uint32_t)idxSlot);
                emit(c, OP_ITER_STEP_UNDEF, 0, 0);
                emit(c, OP_FOR_STEP, srcSlot, (uint32_t)idxSlot);
                cursor = n->index + 1;
            }
            if (n->defaultPos) {
                emit(c, OP_DUP, 0, 0);
                emit(c, OP_IS_UNDEF, 0, 0);
                uint32_t j = emit(c, OP_JMP_IF_FALSE, 0, 0);
                emit(c, OP_POP, 0, 0);
                compile_default_expr(c, n->defaultPos);
                patch_jump(c, j);
            }
            pattern_assign_walk(c, n, 0); /* [v, sub] -> [v] either root */
            continue;
        } else {
            if (root->isObject) emit(c, OP_DUP, 0, 0); /* the read's copy */
            if (root->isObject) {
                emit(c, OP_GET_PROP,
                     pool_add(c, m_ptr_value(m_string_new(
                         n->key, (uint32_t)strlen(n->key)))), 0);
            } else {
                uint32_t skip = n->index > cursor ? n->index - cursor : 0;
                for (uint32_t s = 0; s < skip; s++) {
                    emit(c, OP_FOR_ELEM, (uint32_t)srcSlot, (uint32_t)idxSlot);
                    emit(c, OP_ITER_ELEM, (uint32_t)iterSlot, (uint32_t)idxSlot);
                    emit(c, OP_POP, 0, 0);
                    emit(c, OP_FOR_STEP, (uint32_t)srcSlot, (uint32_t)idxSlot);
                }
                emit(c, OP_FOR_ELEM, (uint32_t)srcSlot, (uint32_t)idxSlot);
                emit(c, OP_ITER_ELEM, (uint32_t)iterSlot, (uint32_t)idxSlot);
                emit(c, OP_ITER_STEP_UNDEF, 0, 0);
                emit(c, OP_FOR_STEP, srcSlot, (uint32_t)idxSlot);
                cursor = n->index + 1;
            }
            if (n->defaultPos) {
                emit(c, OP_DUP, 0, 0);
                emit(c, OP_IS_UNDEF, 0, 0);
                uint32_t j = emit(c, OP_JMP_IF_FALSE, 0, 0);
                emit(c, OP_POP, 0, 0);
                compile_default_expr(c, n->defaultPos);
                /* spec NamedEvaluation (SetFunctionName): an anonymous
                 * function definition bound by the default takes the
                 * target's name — fires only on the default-ran path,
                 * value on top (any target: locals, upvalues, globals) */
                if (n->name && is_anonymous_fn_def_at(c, n->defaultPos))
                    emit_infer_fn_name_top(c, n->defaultPos, n->name,
                                           UINT32_MAX);
                patch_jump(c, j);
            }
        }
        pattern_assign_leaf_store(c, n);
    }

    /* spec: on normal completion of a pattern with no rest element,
     * IteratorClose the iterator with the normal completion — an
     * iterator that still has items never leaks its return() un-run */
    int hasRest = 0;
    for (PNode* n = root->child; n; n = n->next)
        if (n->isRest) hasRest = 1;

    /* trailing elisions: positions past the last leaf still step the
     * iterator per the commas-not-elements law */
#ifdef MIKRO_DEBUG_PATTERNS
    fprintf(stderr, "[dstr] trailing-elision isArrayPattern=%d hasRest=%d cursor=%u arrayLen=%u\n",
            isArrayPattern, hasRest, cursor, root->arrayLen);
#endif
    if (isArrayPattern && !hasRest) {
        for (uint32_t i = cursor; i < root->arrayLen; i++) {
            emit(c, OP_FOR_ELEM, (uint32_t)srcSlot, (uint32_t)idxSlot);
            emit(c, OP_ITER_ELEM, (uint32_t)iterSlot, (uint32_t)idxSlot);
            emit(c, OP_POP, 0, 0);
            emit(c, OP_FOR_STEP, (uint32_t)srcSlot, (uint32_t)idxSlot);
        }
        cursor = root->arrayLen;
    }

    /* close the freshly minted iterator on abrupt completions only */
    if (isArrayPattern) {
        emit(c, OP_POP_HANDLER, 0, 0);
        uint32_t jOver = emit(c, OP_JMP, 0, 0);
        patch_at(c, abruptHandler, c->unit->codeCount);
        /* IteratorStep-abrupt (the next() call or the result read
         * abrupts) latched [[done]] — no close for this record */
        uint32_t overAbrClose = emit(c, OP_JMP_IF_DONE, 0, (uint32_t)idxSlot);
        emit(c, OP_ITER_CLOSE, (uint32_t)iterSlot, 1); /* throw completion */
        emit(c, OP_ITER_CLOSE_END, 0, 1);
        patch_at(c, overAbrClose, c->unit->codeCount);
        emit(c, OP_THROW, 0, 0);
        patch_jump(c, jOver);
        if (!hasRest) {
            uint32_t overClose = emit(c, OP_JMP_IF_DONE, 0, (uint32_t)idxSlot);
            emit(c, OP_ITER_CLOSE, (uint32_t)iterSlot, 0); /* normal completion */
            emit(c, OP_ITER_CLOSE_END, 0, 0);
            patch_at(c, overClose, c->unit->codeCount);
        }
        /* the parked RHS stays live as the expression's value: at the
         * top level only, push a copy of it (GET_LOCAL, not dup — the
         * $i slot sits on top), then drop the protocol slots (stack +
         * records), then the source slot — the pushed copy survives
         * as the value; a nested walk produces no expression value, so
         * it drops without pushing a copy */
        if (topLevel) emit(c, OP_GET_LOCAL, (uint32_t)srcSlot, 0);
        drop_local_record(c, (uint32_t)idxSlot);
        c->patCloseCount--; /* the walk's own close is emitted */
        drop_local_record(c, (uint32_t)iterSlot);
        drop_local_record(c, (uint32_t)srcSlot);
    } else {
        /* object roots carry no mint — the parked rhs is the value at
         * the top level, dropped here; a nested walk yields nothing */
        if (topLevel) emit(c, OP_GET_LOCAL, (uint32_t)srcSlot, 0);
        drop_local_record(c, (uint32_t)srcSlot);
    }
}

void emit_pattern_assign(Compiler* c, PNode* root) {
    /* [rhs] -> [rhs]: every leaf takes copies; the parked RHS ends up
     * as the expression's value — depth-neutral, frame-neutral */
    pattern_assign_walk(c, root, 1);
}


/*
 * Splice a scratch unit's code (and pool) into a destination unit. Pool
 * references in four opcodes and absolute jump targets shift; the function
 * table is global and needs no remap. This is how `for` parses its update
 * expression at the textual position but emits it after the loop body.
 */
