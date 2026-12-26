/* compile-internal.h — the implementation surface shared between
 * compile.c (the recursive-descent spine) and the compiler strata
 * (compile-class.c — the classes tier; compile-scan.c and
 * compile-pattern.c — the pattern tier). Engine-internal
 * only: never installed, never included by the runtime/io/crypto tiers
 * or the leaf — the lint classes it engine-private.
 * compile.h stays the public engine interface (Program and the
 * compile_program entry). */
#ifndef MIKRO_COMPILE_INTERNAL_H
#define MIKRO_COMPILE_INTERNAL_H
#include "compile.h"
#include "lex.h"
#include "regex.h"   /* RE_INF and the opcode helpers the strata use */
#include "value.h"
#include "host.h"    /* the registry table ids (the FK_* fanout) */

#define LOCALS_MAX 1024

typedef struct {
    char* name; /* owned; transfers from id tokens or scans */
    uint32_t slot;
    int isConst;
    int isVar; /* var-kind: `var`/function declarations and params —
                  spec-legal to redeclare (one binding, later textual
                  sites assign); 0 = let-kind (lexical collision error) */
    int isClassName; /* engine-minted: the class-name lexical binding
                  (spec classScope). Immutable — but a write throws a
                  runtime TypeError (PutValue order), not the  
                  compile-time refusal user consts get                */
} Binding;

typedef struct CScope {
    struct CScope* parent;
    uint32_t entry;
} CScope;

typedef struct LoopCtx {
    uint32_t start;        /* continue target (update/cond, per loop form) */
    int isSwitch;          /* breakable context that continue skips past */
    int isBlock;           /* a labelled block's break-only ctx: unlabeled
                              `break` may not bind to it (spec) — only a
                              labelled break targets it */
    uint32_t breaks[64];   /* patch positions for break */
    uint32_t nBreaks;
    uint32_t conts[64];   /* patch positions for continue (for-forms learn
                           * the target only after the body is compiled) */
    uint32_t nConts;
    uint32_t contFloor;    /* localCount continue restores to (keeps headers) */
    uint32_t breakFloor;   /* localCount break restores to */
    uint32_t closeFloor;   /* slot floor for closing captured cells */
    uint32_t seq;          /* push order vs finally pushes (nesting order) */
    int32_t iterSlot;      /* protocol-close slot ($iter sync / $ait async);
                              -1 = no iterator to close */
    uint8_t iterAsync;     /* for-await: the AFOR_CLOSE/await/CLOSE_END triplet */
} LoopCtx;

typedef struct {
    int tstack;
    int tbrace[8];
    int parenDepth;
    uint8_t pcontrol[32];
    int pendingKw;
} MLexMode;

typedef struct Compiler Compiler;
typedef struct ClassField ClassField;
typedef struct PrivMember PrivMember;
typedef struct PrivDef PrivDef;
typedef struct PrivTable PrivTable;

struct PrivDef {
    char* name;      /* owned; includes the '#' */
    uint32_t id;     /* program-global private id (Program.privIdCounter) */
    uint32_t kindSeen; /* bit 1: field/method (or anything regular);
                          bit 2: getter half; bit 4: setter half. One
                          getter + one setter may coexist (spec pair);
                          every other repeat is a duplicate */
};

/* a class's private-name table; the parent link is the enclosing class's
 * table (borrowed, owned by that class's compile scope) — private names
 * are visible through arbitrarily nested classes/functions (spec), the
 * nearest declaration wins. */
struct PrivTable {
    PrivDef* entries;
    uint32_t count;
    const PrivTable* parent;
};

struct Compiler {
    Lexer lx;
    Token buf[4];
    /* per-slot end offsets of the peeked tokens, shifted with
     * buf by adv(); lastConsumed is the offset just past the last token
     * the parser consumed — the exact fn-body span end */
    size_t lastEnd[4];
    size_t lastConsumed;
    uint32_t firstDefault; /*  see FnDef (UINT32_MAX = none) */
    int tcount;
    Program* prog;       /* the shared module (functions live here) */
    Program* unit;       /* code currently emitted into */
    char* classNameHint; /* an anonymous class expression directly bound
                          * to a declarator/assignment inherits this name
                          * (node: statics see it) — set before the rhs
                          * parse; parse_class consumes it at entry */
    Binding locals[LOCALS_MAX];
    uint32_t localCount;
    CScope* scope;
    Compiler* enclosing; /* null for top level */
    int isFunction;
    uint32_t restSlot; /* UINT32_MAX = none (see FnDef.restSlot) */
    uint32_t selfSlot; /* the named-fn-expr self binding's slot — invisible
                        * to declaration collision checks, visible to reads */
    uint32_t defIdx; /* index into prog->functions — never a pointer; the
                        array reallocs as nested functions register */
    LoopCtx loops[64];
    int loopDepth;
    /* function-scoped labels (spec): active entries pin the loopDepth of
     * their target context — what `break L`/`continue L` binds to. Nested
     * labels on one loop share the outermost index (depthBase); labels
     * on plain statements are bound but not breakable. */
    struct { char* name; int depthBase; int breakable; } labels[128];
    int lcount;
    /* postfix ++/-- target tracking: the last emitted read that is still
     * addressable as a bare binding (0 none, 1 local, 2 upvalue) */
    uint8_t lastReadKind;
    uint32_t lastReadInfo;
    /* prefix ++/-- on a member target: nonzero while the operand chain
     * parses; the terminal accessor arm consumes it and emits the
     * read-modify-write that pushes the new value */
    /* pattern parameters deferred: their prelude (destructure-from-slot)
     * emits after the arguments-slot record exists — emitting inside
     * parse_params made the parked/leaf slot numbers collide with the
     * arguments slot the VM plants at nparams. Bound: 8 pattern params.
     * plain-defaults are deferred too (same list discipline): a default
     * like `x = arguments[2]` resolves `arguments` at compile time —
     * compiling inline, before the arguments binding exists, turned it
     * into an undeclared-read ReferenceError. */
    struct PNode* deferredPats[8];
    uint32_t deferredSlots[8];
    uint32_t deferredCount;
    size_t deferredDefPos[8];   /* default expressions (first token pos) */
    uint32_t deferredDefSlot[8];
    uint32_t deferredDefCount;
    int prefixUpdate;    int inFieldInit; /* class field initializer / static block: the
                       spec's early error — `arguments` is banned */
    int isAsync; /* compiling an async function: `await` is legal and
                    returns settle its promise */
    int isCtor;  /* compiling a class constructor: returns yield `this` */
    uint8_t isDerived;    /* ...and its class has an `extends` clause */
    int superHome; /* >0 while compiling a method/accessor/field-initializer/
                      derived-ctor unit (or an arrow nested anywhere inside
                      one): the spec's [[HomeObject]] exists for this unit,
                      so `super.x` / `super[x]` are legal here. Plain
                      functions reset it; arrows inherit it */
    int superBase; /* >0 while parsing the suffix of a super reference:
                      the receiver slot is `this` (OP_GET_THIS) and the
                      lookup base is proto(home) (OP_SUPER_BASE); the
                      member arms emit the super opcode set */
    int homeCtx;   /* the home context of the enclosing class/literal —
                      1 = object literal member (home = the literal),
                      2 = instance member / constructor (home = the
                      methods object), 3 = static member (home = the
                      class constructor), 0 elsewhere. Read by
                      compile_expr_function to mint FnDef.homeKind;
                      class/literal member arms set it around their
                      compiles */
    int homeInstSlot; /* class statements: the hidden frame-local slot
                      holding the methods object (the instance-member
                      home); -1 elsewhere. Set by compile_class_tail */
    int homeClsSlot;  /* ...the class constructor (the static-member
                      home); -1 elsewhere */
    int lexInDerivedCtor; /* arrows only: this body sits inside a derived
                           * class constructor's function environment,
                           * through arrow nesting alone — the spec's
                           * transitive super() reach (any non-arrow
                           * function boundary resets it, like the
                           * arguments ban) */
    ClassField* ctorFields; /* the enclosing class's instance fields — the
                               super() call sites emit them right after the
                               super returns (spec); null otherwise       */
    uint32_t nCtorFields;
    PrivMember* ctorPrivMembers; /* ditto: the instance private elements */
    uint32_t nCtorPrivMembers;
    int noCalls; /* parsing a `new` callee: postfix must not eat '(' */
    /* finally semantics: hidden wrapper functions to run on abrupt exits
     * (return/break/continue/throw) of this unit. A unit with wrappers is
     * "finally-guarded"; emit_abrupt_unwind emits them innermost-first. */
    uint32_t finallyFns[16]; /* function-table indexes, innermost last */
    uint32_t finallyCount;
    uint32_t finallySeq[16]; /* push order per finally (for the unwind
                             * merge; innermost last) */
    /* in-flight destructuring pattern iterators : an abrupt
     * completion — return()/throw() across a suspended yield — must
     * IteratorClose them with the pending completion (spec's
     * ReturnIfAbrupt through pattern evaluation). Seq-ordered with
     * loops and finallys in emit_abrupt_unwind's three-way merge. */
    int32_t patCloseSlots[8]; /* local index of the pattern's $iter */
    uint32_t patCloseSeq[8];  /* push order, innermost last          */
    uint32_t patCloseCount;
    uint32_t seqCounter;     /* nesting-order counter for loops and finallys */
    /* optional chaining (a?.b): every '?.' in the active postfix chain
     * jumps to the shared end label when the receiver is nullish; the
     * whole chain evaluates to undefined then. */
    uint32_t optEnd[16];     /* OP_JMP placeholders, patched at chain end */
    uint32_t optEndCount;
    int optChainNext;        /* set by '?.': member may omit '.'          */
    uint32_t optChainDepth;  /* > 0 while inside a ?. chain               */
    int optRefMaySpill;      /* > 0 while a member read inside this chain */
                             /* spilled its receiver (OP_SPILL_BASE) — */
                             /* the chain end then lays down an OP_CLEAR_ */
                             /* ref pad that only the nullish short- */
                             /* circuit path executes, disarming the */
                             /* pending reference spill so the enclosing */
                             /* parens' INSERT_REF/DELETE_REF no-ops */
    int optDeleteMaySkip;    /* > 0 while a delete terminal fired inside  */
                             /* this chain (OP_DELETE_PROP/OP_DELETE_ */
                             /* index) — the chain end lays down a pad */
                             /* that POPs the chain's undefined and pushes */
                             /* M_TRUE on the nullish path (spec: delete */
                             /* of a non-reference yields true) */
    int chainHasBase;        /* top-of-stack is a callee with a receiver  */
                             /* below it (member/bracket read) — picks */
                             /* invoke over call for optional calls */
    int refParenDepth;       /* parenthesized expressions being compiled   */
                             /* (member reads at depth>0 spill the receiver*/
                             /* to the VM's refBase for the enclosing */
                             /* paren to decide — spec Reference */
                             /* transparency) */
    int refPending;          /* 1 between a member's spill and its        */
                             /* enclosing paren boundary (the only reader) */
    int refPushed;           /* true when this chain's parens spilled  */
                             /* its receiver via OP_INSERT_REF (claimed */
                             /* at the chain prologue from */
                             /* refPushedFromParens): the enclosing */
                             /* call/tag arm consumes it with invoke */
    int refPushedFromParens; /* the parens exit's pending hand-off —    */
                             /* set at most once per parens, claimed */
                             /* verbatim by the very next chain */
                             /* prologue; never survives a chain boundary*/
                             /* its receiver via OP_INSERT_REF: the */
                             /* enclosing call/tag arm consumes it with */
                             /* invoke ([receiver, callee] layout) */
    /* OP_CLOSURE operand-b patches: the hidden finally wrapper compiles
     * after the sites that call it, so its upvalue count is only known at
     * the end of parse_try. (fnIdx, instrPos) pairs, patched then. */
    uint32_t upvaluePatchFns[128];
    uint32_t upvaluePatchAt[128];
    uint32_t nUpvaluePatches;
    int inFinallyWrapper;    /* compiling a wrapper body: return/break/
                                continue are static errors (the wrapper
                                must not swallow them) */
    int sawAwait;            /* this unit emitted OP_AWAIT (the finally
                                wrapper compiles async IFF its body
                                awaits —    ) */
    int isMethod;            /* this unit is a shorthand method / accessor
                                (spec gives no own .prototype) */
    int isGenerator;         /* this unit is a generator body :
                                yield/yield* compile to the real opcodes;
                                the call site mints the face            */
    int isAsyncGen;          /* an async-generator body : the shape
                                is documented-out; yields compile to the
                                loud runtime refusal — the class stays
                                parseable so real bundles that merely
                                declare one keep loading (pikodb's
                                async *iterate, the bundle-gate law)      */
    int inNullishRhs;        /* ?? RHS context: && or || directly under
                                ?? is a SyntaxError per spec */
    /* — the private-element tier — the enclosing class's private
     * table (null outside a class). Nested classes build their own with
     * the outer table as parent, so enclosing private names resolve
     * through the chain. */
    PrivTable* privTable;
    /* compiling `delete <operand>`: the terminal member step of the
     * operand's postfix chain emits OP_DELETE_* instead of reading.
     * The flag dies when the terminal step is reached (or the operand
     * turns out not to be a member reference). */
    int deleteMode;
    int tplDepth; /* >0 while parsing an interpolation body: tpl tokens
                    in postfix position there close the template, they
                    are not a tag; 0 means a postfix template is tagged
                    (the deviation-6 static SyntaxError) */
    uint32_t unitNparams;  /* this unit's parameter count (parse_params'
                              n incl. rest/pattern hidders; the TDZ window
                              for parameters) */
    int exprDepth; /* native recursion budget for the expression
                      parser (parse_unary nesting) — past the ceiling
                      the parser cerror()s (SyntaxError) instead of
                      exhausting the C stack */
    int stmtDepth; /* same budget for statement/block nesting        */
    uint32_t paramTdzFloor; /* UINT32_MAX = the default/pattern-key
                               expression being compiled is not inside a
                               parameter initializer; otherwise the index of
                               the parameter whose initializer is running —
                               reads of params at slot >= this are TDZ reads */
};


typedef struct ClassField {
    char* name;      /* owned plain string */
    size_t defaultPos; /* 0 = no initializer */
    size_t keyPos;
    int isStatic;    /* 1: install on the constructor, at class creation */
    uint32_t initFn; /* static fields with initializers: FK_INIT fnIdx (0 = none) */
} ClassField;

typedef struct {
    char* name;      /* owned; null for computed names */
    uint32_t fnIdx;
    size_t namePos;  /* source position for static-interleave ordering
                        (the '[' of a computed key) */
    int isStatic;
    uint32_t keyFn;  /* computed name: FK_INIT fnIdx + 1 (0 = literal name).
                        Evaluated at class creation, in element order */
    int kind;        /* 0 method, 1 getter, 2 setter */
} ClassMember;

/* the private-member enumeration bound: test262's unicode identifier
 * conformance classes declare one #member per ID_Start codepoint in a
 * single class (>8000 sites) — the bound must cover the conformance
 * shape; it stays finite (compile-time stack arrays sized by it) and
 * functional members (methods/accessors) keep their own smaller bound
 * on the FnProp side slot. */
#define PRIV_MEMBERS_MAX 16384

typedef struct PrivMember {
    char* name;      /* owned; includes the '#' */
    uint32_t id;     /* the declaration-site id (OP_*_PRIV operand a) */
    uint32_t fnIdx;  /* methods & accessors; UINT32_MAX for fields */
    size_t defaultPos; /* fields with initializers: 1st token pos (0 = none) */
    size_t keyPos;   /* source position (static-interleave ordering) */
    uint32_t initFn; /* static fields with initializers: FK_INIT fnIdx + 1 */
    int isStatic;
    int kind;        /* 0 field/method, 1 getter, 2 setter */
} PrivMember;

/* — declaration prescan types (used across expression and function compilation) — */

typedef struct {
    char* name;   /* owned */
    size_t start;  /* source offset of 'function' */
    size_t end;    /* source offset just past body '}' */
} HoistRec;

typedef struct {
    char* name;   /* owned; transfers to a binding at region entry */
    int isConst;
    int isVar;    /* decl keyword was `var` (redeclarable) */
    size_t pos;
} LetRec;

/* one named import binding: initialized at region entry, exactly like a
 * hoisted function's closure — ESM bindings exist before the module body
 * runs */
typedef struct {
    char* imported;  /* owned: the export name in the module; null for a
                        default import (binds the namespace object) */
    char* local;     /* owned: the local binding name */
    uint32_t moduleIndex; /* (uint32_t)-1: unknown specifier — the parse pass reports it */
    size_t pos;
    uint8_t isDefault;
} ImportRec;

typedef struct {
    HoistRec* fns;
    uint32_t fnCount;
    LetRec* lets;
    uint32_t letCount;
    ImportRec* imports;
    uint32_t importCount;
    int err; /* the scan hit a lexer error (already printed); do not re-lex */
} RegionScan;

enum {
    FK_EXPR,   /* function (params) { body }   (anonymous only) */
    FK_METHOD, /* object-literal shorthand: (params) { body } */
    FK_ARROW,  /* (params) => body-block-or-expr */
    FK_ARROW1, /* param => body-block-or-expr */
    FK_STATIC_BLOCK, /* class `static { … }` — synthetic zero-param body */
    FK_INIT,         /* bare expression returning its value (static fields) */
};

#define PATTERN_MEMBER_MSG \
    "member targets in destructuring patterns are not in the Mikro profile"

typedef struct PNode {
    struct PNode* next;   /* sibling element */
    struct PNode* child;  /* first element if isPattern */
    int isPattern;        /* nested object/array pattern */
    int isObject;         /* which flavor (root and nested only) */
    int isRest;           /* array rest leaf: `...name` */
    int predeclared;      /* collect phase declared this leaf (fresh slot) */
    uint32_t bslot;       /* the target slot (rigged by collect / lookup) */
    char* name;           /* leaf binding name (owned until collected) */
    size_t namePos;
    char* key;            /* object leaf: property key text (owned) */
    uint32_t index;        /* array leaf: element index at build time */
    size_t defaultPos;     /* 0 = no default; else source byte offset */
    uint32_t arrayLen;     /* array root only: total comma positions —
                            * the elision step budget when no leaf/rest
                            * claims them */
    size_t pos;           /* general error offset */
} PNode;

/* ——— shared faces (definitions move, visibility widened) ——— */
Token adv(Compiler* c);
int async_name_claim_scan(Compiler* c);
void begin_scope(Compiler* c);
_Noreturn void cerror(size_t pos, const char* fmt, ...);
void compile_default_expr(Compiler* c, size_t pos);
uint32_t compile_expr_function(Compiler* parent, size_t pos, int kind, const char* debugName, int isAsync, int genKind, size_t spanPos);
void declare_binding(Compiler* c, size_t pos, char* name, int isConst, int isVar);
void default_expr_skip(Compiler* parent, size_t pos);
uint32_t emit(Compiler* c, uint8_t op, uint32_t a, uint32_t b);
void emit_identifier_read(Compiler* c, const char* name, size_t pos);
void emit_infer_fn_name_top(struct Compiler* c, size_t rhsPos, const char* nameText, uint32_t poolIdx);
void enter_region(Compiler* c, RegionScan* rs);
Binding* find_binding_in_scope(Compiler* c, const char* name);
const PrivDef* find_priv(Compiler* c, const char* name);
uint32_t fixed_nparams(uint32_t nparams, uint32_t restSlot);
void flush_param_preludes(Compiler* f);
int is_reserved(const char* s);
void m_lex_mode_restore(Lexer* lx, const MLexMode* m);
void m_lex_mode_save(MLexMode* m, const Lexer* lx);
void parse_assignment(Compiler* c);
uint32_t parse_call_args(Compiler* c, uint32_t* spreadMask);
uint32_t parse_params(Compiler* f);
void parse_statement(Compiler* c);
uint32_t pool_add(Compiler* c, MValue v);
uint32_t register_fndef(Compiler* c, const char* name);
void reserve_home_locals(Compiler* f, size_t pos);
void scan_class_privates(Compiler* c, size_t bodyPos);
void scan_region(Lexer* lx, int depthBase, RegionScan* rs);
void skip_braces(Compiler* c);
void skip_parens(Compiler* c);
int str_is(Token t, const char* s);
Token tok(Compiler* c, int k);
char* xstrdup(const char* s);
void patch_jump(Compiler* c, uint32_t idx);
void patch_at(Compiler* c, uint32_t idx, uint32_t target);
int is_anonymous_fn_def_at(struct Compiler* c, size_t pos);
Binding* find_binding(Compiler* c, const char* name);
int const_through_chain(Compiler* c, const char* name);
int resolve_upvalue(Compiler* f, const char* name);
int member_after_literal(Compiler* c, size_t from, TokenType open);
struct PNode* parse_pattern_build(Compiler* c, int isObj, int depth);
void emit_pattern(Compiler* c, struct PNode* root, int isConst, int isVarDecl);
void emit_pattern_assign(Compiler* c, struct PNode* root);
void pattern_assign_walk(Compiler* c, PNode* root, int topLevel);
void pnode_free(struct PNode* n);
char* hidden_name(void);
void skip_default_tokens_impl(Compiler* c, int stopSemi, int stopParen);
void skip_default_tokens(Compiler* c);
void skip_default_tokens_param(Compiler* c);

/* the classes stratum's exports (used by the statement tier) */
void parse_class(Compiler* c, int isDecl, size_t classPos);
void emit_field_prelude(Compiler* f, ClassField* fields, uint32_t nFields, const PrivMember* privs, uint32_t nPrivs);
void emit_private_prelude(Compiler* f, const PrivMember* privs, uint32_t n);
void emit_super_class_expr(Compiler* c);

#endif /* MIKRO_COMPILE_INTERNAL_H */
