#ifndef MIKRO_COMPILE_H
#define MIKRO_COMPILE_H

#include "common.h"
#include "value.h"

/*
 * Bytecode — the Mikro profile instruction set; the compiler emits
 * the register/stack discipline (arithmetic, locals, control flow, frames).
 */

/*
 * The opcode set is one list: the enum below and the --dump name
 * table (engine/dump.c) both expand MIKRO_OPS. An opcode added here
 * without a name string fails the build — names can never drift to '?'.
 */
#define MIKRO_OPS(X) \
    X(OP_CONST = 0, "CONST"),  /* a = pool index     push pool[a]                    */ \
    X(OP_GET_GLOBAL, "GET_GLOBAL"), /* a = global index   push the global object          */ \
    X(OP_POP, "POP"),       /* discard top of stack                                */ \
    X(OP_ADD, "ADD"),       /* pop b, pop a; push a + b (spec Add: concat-or-sum) */ \
    X(OP_SUB, "SUB"), \
    X(OP_MUL, "MUL"), \
    X(OP_DIV, "DIV"), \
    X(OP_MOD, "MOD"),       /* IEEE fmod == the spec's % operator                 */ \
    X(OP_NEG, "NEG"),       /* unary minus (ToNumber)                             */ \
    X(OP_TO_NUM, "TO_NUM"),    /* unary plus (ToNumber)                        */ \
    X(OP_NOT, "NOT"),       /* unary ! (ToBoolean)                                */ \
    X(OP_LOOSE_EQ, "LOOSE_EQ"),  /* ==   — spec LooseEquality                          */ \
    X(OP_STRICT_EQ, "STRICT_EQ"), /* ===  — content for strings, IEEE for numbers        */ \
    X(OP_LT, "LT"), X(OP_GT, "GT"), X(OP_LE, "LE"), X(OP_GE, "GE"), \
    X(OP_GET_LOCAL, "GET_LOCAL"), /* a = slot; push stack[a]                             */ \
    X(OP_SET_LOCAL, "SET_LOCAL"), /* a = slot; stack[a] = top (top stays — value)       */ \
    X(OP_DUP, "DUP"),       /* push a copy of top                                  */ \
    X(OP_POP_N, "POP_N"),     /* a = count; discard a values                        */ \
    X(OP_JMP, "JMP"),       /* a = absolute target                                */ \
    X(OP_JMP_IF_FALSE, "JMP_IF_FALSE"), /* a = absolute target; pop, jump unless truthy    */ \
    X(OP_JMP_IF_TRUE, "JMP_IF_TRUE"),  /* a = absolute target; pop, jump if truthy        */ \
    X(OP_CLOSURE, "CLOSURE"),    /* a = fn def index, b = n upvalues; push closure    */ \
    X(OP_CALL, "CALL"),       /* a = argc; callee under args on the stack           */ \
    X(OP_RETURN, "RETURN"),     /* pop return value; unwind to caller frame           */ \
    X(OP_GET_UPVALUE, "GET_UPVALUE"),  /* a = upvalue index; push cell's value            */ \
    X(OP_SET_UPVALUE, "SET_UPVALUE"),  /* a = upvalue index; cell <- top (top stays)      */ \
    X(OP_NEWARR, "NEWARR"),    /* a = n; pop n values, push array                     */ \
    X(OP_NEWOBJ, "NEWOBJ"),    /* a = n; pop 2n (key,val) pairs, push object          */ \
    X(OP_GET_PROP, "GET_PROP"),  /* a = pool name; pop obj, push obj.name               */ \
    X(OP_SET_PROP, "SET_PROP"),  /* a = pool name; [obj,val] -> obj.name = val, push val */ \
    X(OP_INIT_FIELD, "INIT_FIELD"), /* a = pool name; [obj,val] -> own data prop W|E|C, \
                   * push val (class fields: [[DefineOwnProperty]], a \
                   * proto setter never intercepts — node-probed) */ \
    X(OP_GET_INDEX, "GET_INDEX"),  /* [obj, key] -> value                                */ \
    X(OP_SET_INDEX, "SET_INDEX"),  /* [obj, key, val] -> assigned, push val              */ \
    X(OP_INVOKE, "INVOKE"),    /* a = argc; [obj, fn, args...] with this = obj        */ \
    X(OP_GET_THIS, "GET_THIS"),  /* push the frame's this                               */ \
    X(OP_DUP2, "DUP2"),      /* duplicate top two stack values                      */ \
    X(OP_IS_UNDEF, "IS_UNDEF"),  /* pop v; push (v === undefined)                       */ \
    X(OP_CLOSE_SLOTS, "CLOSE_SLOTS"), /* a = slot floor; close open cells >= base+a (loops) */ \
    X(OP_SWAP, "SWAP"),     /* exchange top two stack values                       */ \
    X(OP_INC_PROP, "INC_PROP"), /* a = pool name, b = dec flag; pop obj; obj.name +-1; push old */ \
    X(OP_INC_INDEX, "INC_INDEX"),  /* a = dec flag; [obj,key] -> key +-1; push old    */ \
    X(OP_INC_PROP_NEW, "INC_PROP_NEW"), /* a = pool name, b = dec flag; pop obj; obj.name +-1; push new */ \
    X(OP_INC_INDEX_NEW, "INC_INDEX_NEW"), /* a = dec flag; [obj,key] -> key +-1; push new (prefix) */ \
    X(OP_TYPEOF, "TYPEOF"),   /* pop v; push the type-name string                  */ \
    /* pattern & spread ops (destructuring, spreads) */ \
    X(OP_ARR_APPEND, "ARR_APPEND"), /* [arr, val] -> arr (literal builder)            */ \
    X(OP_ARR_SPREAD, "ARR_SPREAD"),/* [arr, src] -> arr; src is array or string       */ \
    X(OP_ARR_REST, "ARR_REST"),  /* a = from; [src] -> new array of [from, len)      */ \
    X(OP_OBJ_PUSH, "OBJ_PUSH"),  /* a = pool key; [obj, val] -> obj (literal builder) */ \
    X(OP_OBJ_SPREAD, "OBJ_SPREAD"),/* [dst, src] -> dst, copies src's own props        */ \
    X(OP_CALL_SPREAD, "CALL_SPREAD"),      /* a = fixed argc; spread array above them   */ \
    X(OP_INVOKE_SPREAD, "INVOKE_SPREAD"),    /* a = fixed argc; [obj, fn, fixed..., arr]  */ \
    X(OP_DROP_SLOT, "DROP_SLOT"),  /* a = slot; remove that stack slot: shift the \
                      values above it down one (pattern machinery; open \
                      cells above are relocated with it)             */ \
    X(OP_NEW, "NEW"),       /* a = argc; construct: fresh obj with the callee's \
                      prototype, call the callee with this = fresh  */ \
    X(OP_MAKE_CLASS, "MAKE_CLASS"), /* a = ctor fnIdx, b = method pairs; attach the methods \
                      object as both the instances' prototype and the \
                      constructor's class record                    */ \
    X(OP_INSTANCEOF, "INSTANCEOF"), /* [ctor?, value] -> bool: proto-chain membership  */ \
    X(OP_RETURN_THIS, "RETURN_THIS"),      /* constructor fall-off: return the instance */ \
    X(OP_CTOR_RETURN, "CTOR_RETURN"),      /* constructor return: object wins, else this */ \
    X(OP_PUSH_HANDLER, "PUSH_HANDLER"), /* a = catch pc; arm a throw handler for this frame */ \
    X(OP_POP_HANDLER, "POP_HANDLER"),  /* disarm the innermost handler                     */ \
    X(OP_THROW, "THROW"),        /* pop v; raise it as an exception                   */ \
    X(OP_NEW_REGEXP, "NEW_REGEXP"),   /* a = pool source, b = pool flags; push a RegExp   */ \
    X(OP_IS_NULLISH, "IS_NULLISH"),   /* pop v; push (v === null || v === undefined)      */ \
    X(OP_IN, "IN"),           /* [key, obj] -> boolean (own-property existence)   */ \
    X(OP_AWAIT, "AWAIT"),        /* pop v; resolve it per spec (promise/thenable/    */ \
                     /* wrap), suspend the frame on the result — every */ \
                     /* await resumes one microtask later */ \
    X(OP_HALT, "HALT"), \
    X(OP_LOAD_MODULE, "LOAD_MODULE"),  /* a = builtin module index; push the module's namespace object */ \
    X(OP_IMPORT_BUILTIN, "IMPORT_BUILTIN"), /* a = builtin module index; push a promise already \
                          settled with the module's namespace — the \
                          literal-builtin dynamic import arm ; \
                          runtime-resolved loading stays a static error */ \
    /* class inheritance (appended — opcode numbering is fixed for the pool) */ \
    X(OP_SUPER_CALL, "SUPER_CALL"),   /* a = argc; construct the super constructor with \
                        new.target = the active constructor; bind `this` \
                        to the result; push undefined (super()'s value)  */ \
    X(OP_SUPER_CALL_FORWARD, "SUPER_CALL_FORWARD"), /* super() with every frame argument (the \
                        implicit derived constructor's whole body)       */ \
    X(OP_MAKE_CLASS_EXT, "MAKE_CLASS_EXT"), /* a = ctor fnIdx, b = method pairs; stack: \
                        [superClass, ctor, (name, method)*b]             */ \
    /* bitwise family (appended — no renumbering) */ \
    X(OP_BAND, "BAND"), X(OP_BOR, "BOR"), X(OP_BXOR, "BXOR"), X(OP_BNOT, "BNOT"), \
    X(OP_SHL, "SHL"), X(OP_SHR, "SHR"), X(OP_USHR, "USHR"), \
    X(OP_POW, "POW"), \
    X(OP_DELETE_PROP, "DELETE_PROP"), /* a = pool name; [obj] -> remove own prop, push bool */ \
    X(OP_DELETE_INDEX, "DELETE_INDEX"), /* [obj, key] -> remove own prop, push bool          */ \
    X(OP_IMPORT_META, "IMPORT_META"), /* push the module's import.meta object (synthesized) */ \
    X(OP_OBJ_PUSH_DYN, "OBJ_PUSH_DYN"), /* [obj, key, val] -> obj; key ToPropertyKey'd at run time */ \
    X(OP_OBJ_REST, "OBJ_REST"),   /* [src, excludeArr] -> rest object (own enumerable, minus keys) */ \
    X(OP_GET_GLOBAL_DYNAMIC, "GET_GLOBAL_DYNAMIC"), /* a = pool name — undeclared read: throw the spec \
                              ReferenceError at the execution point (catchable) */ \
    X(OP_SET_GLOBAL_DYNAMIC, "SET_GLOBAL_DYNAMIC"), /* a = pool name — strict assignment to an undeclared \
                              name: throw after the rhs evaluated, per spec */ \
    X(OP_STATIC_KEY_GUARD, "STATIC_KEY_GUARD"), /* [key] -> key — spec: a class static element named \
                            "prototype" is a TypeError at class definition */ \
    X(OP_GET_INDEX_KEEP, "GET_INDEX_KEEP"), /* [obj, key] -> [obj, value]: key read that keeps the \
                          receiver on the stack, so bracket-invoked methods \
                          bind `this` (the OP_INVOKE protocol) — like the \
                          dot-call dup + GET_PROP dance */ \
    X(OP_OBJ_ACCESSOR, "OBJ_ACCESSOR"), /* [obj, key, get, set] -> [obj]: install the accessor \
                        pair (either side M_UNDEFINED = absent); the key \
                        ToPropertyKey'd. Definitions (setState) precede \
                        getter calls (deviation: data keys in the same \
                        literal may precede accessors in the key order) */ \
    X(OP_SET_OBJ_PROTO, "SET_OBJ_PROTO"), /* [obj, protoVal] -> [obj]: literal __proto__ semantics \
                         — obj/null retargets the chain, primitives are \
                         ignored (per spec: a no-op, never a data key) */ \
    X(OP_FOR_ELEM, "FOR_ELEM"),     /* a = it slot, b = i slot — for-of element read: \
                        a string yields its code point at unit i (a pair \
                        is one element, per the string iterator spec); \
                        anything else is get_index(it, i)            */ \
    X(OP_FOR_STEP, "FOR_STEP"),     /* a = it slot, b = i slot — for-of index advance: \
                        strings step inside surrogate pairs, the rest +1 */ \
 \
    /* — emitted fusions (rung 2) — \
     * The compile-end peephole (compile.c: peephole_unit) merges these \
     * adjacent pairs in every finalized unit, guarded by the jump-target \
     * set: a pair cuts only when nothing lands on its second member. \
     * No target-carrying opcode (jmp family, PUSH_HANDLER) and no \
     * closure (operand-b patched after emission) is ever a partner, so \
     * no fixup can orphan. One fetch+dispatch per pair disappears; each \
     * arm in the VM is the exact operand-for-operand composition of \
     * its members' arms. */ \
    X(OP_STORE_LOCAL, "STORE_LOCAL"),       /* SET_LOCAL a -> pop: pop into local slot a */ \
    X(OP_CONST_RETURN, "CONST_RETURN"),      /* const a -> return: a = pool; push, then return */ \
    X(OP_PUSH_CONST_CONST, "PUSH_CONST_CONST"),  /* const a -> const b: a,b = pool */ \
    X(OP_PUSH_LOCAL_CONST, "PUSH_LOCAL_CONST"),  /* GET_LOCAL a -> const b: a = slot, b = pool */ \
    X(OP_PUSH_CONST_LOCAL, "PUSH_CONST_LOCAL"),  /* const a -> GET_LOCAL b: a = pool, b = slot */ \
    X(OP_POP_GET_LOCAL, "POP_GET_LOCAL"),     /* pop -> GET_LOCAL a: a = slot */ \
    X(OP_THIS_DUP, "THIS_DUP"),          /* GET_THIS -> dup: push this twice */ \
    X(OP_DUP_GET_PROP, "DUP_GET_PROP"),      /* dup -> GET_PROP a: a = pool; [o] -> [o, o.name] */ \
    X(OP_GET_PROP_LOCAL, "GET_PROP_LOCAL"),    /* GET_PROP a -> GET_LOCAL b: a = pool, b = slot */ \
    /* — the for-of iterator protocol — \
     * The index-desugar stays for the fast containers (array, string, \
     * Set/Map, buffer, the arguments cube); every other object drives \
     * the protocol through the \
     * $iter state local. $iter holds M_UNDEFINED in fast mode. */ \
    X(OP_FOR_OPEN, "FOR_OPEN"),   /* a = $it slot, b = $iter slot: kind-test. Protocol \
                      objects read Symbol.iterator through the chain, \
                      call it (node's TypeError texts on foreign shapes) \
                      and park the iterator in $iter; the absent case \
                      throws "X is not iterable" — never silent       */ \
    X(OP_FOR_LEN, "FOR_LEN"),    /* a = $iter slot, b = $it slot: fast -> the chain-read \
                      "length" (exactly the GET_PROP value); protocol -> \
                      +Infinity (the sentinel parks $i when done)      */ \
    X(OP_ITER_ELEM, "ITER_ELEM"),  /* a = $iter slot, b = $i slot: fast -> nop (the \
                      FOR_ELEM value stands); protocol -> pop the index \
                      stub, call next(), examine the result object, \
                      push value or M_ITER_DONE (parking $i = Infinity) */ \
    X(OP_ITER_PEEK, "ITER_PEEK"),  /* a = absolute target: top == M_ITER_DONE -> pop and \
                      jump (the done exit); any other value stands      */ \
    X(OP_ITER_CLOSE, "ITER_CLOSE"), /* a = $iter slot: protocol -> read "return" through \
                      the chain, call it if present, discard; the break \
                      path's last opcode (normal completion never calls \
                      return() — node's law)                             */ \
    /* — generators — \
     * Calling a generator never runs the body: the call site mints a \
     * face object (next/return/throw/@@iterator) wrapping one GC-held \
     * generator node. The body runs only from the driver (below). */ \
    X(OP_YIELD, "YIELD"),      /* [v] -> hand v to the driver: capture every frame \
                      from the generator's floor to the top into the \
                      node (a yield inside a finally wrapper suspends \
                      the whole chain), park resumePc=pc+1 and \
                      thunkPc=in.b, then unwind to the driver boundary \
                      with v — exactly OP_AWAIT's data shape minus the \
                      promise. in.b: the return-completion thunk's pc \
                      (emit order: the thunk follows the op)          */ \
    X(OP_YIELD_STAR, "YIELD_STAR"), /* [delegateSrc] -> GetIterator, park the body at \
                      resumePc=pc+1 (the delegate's return value lands \
                      there when it exhausts), first-pull the delegate \
                      inline: done -> push res.value and flow on; \
                      not-done -> boundary-unwind with res.value. The \
                      driver owns every later drive of the delegate \
                      (next/return/throw forwarded into it, the \
                      fwd/fwdthrow probe laws); in.b: the return- \
                      completion thunk, same law as OP_YIELD           */ \
    /* — for await...of : the async-iteration consumer. \
     * Emitted by parse_for only inside async bodies; every suspension \
     * rides the ordinary OP_AWAIT of the enclosing async frame, so \
     * these three ops carry no resume logic at all: \
     * AFOR_BOOT [src-aligned $ait, b=$sync]: read @@asyncIterator \
     * through the chain (fallback: @@iterator + $sync=1 — spec's \
     * sync carriage, values awaited per element), call it, park \
     * the iterator in $ait; refusal texts mirror for-of's \
     * AFOR_NEXT {a=$ait, b=$res}: the async carriage — call next(), \
     * store the next-promise in $res (awaited by the next emission) \
     * AFOR_WRAP {a=$ait, b=$res}: the sync carriage — \
     * %AsyncFromSyncIteratorPrototype%.next(): the sync next() call, \
     * the continuation's PromiseResolve law (Get(value,'constructor') \
     * synchronous when the element is a promise) and the unwrap \
     * reaction all fire inside the wrap; the fresh wrap promise is \
     * stored in $res — the following OP_AWAIT is the loop's single \
     * Await(nextResult) hop, node-true \
     * AFOR_CLOSE {a=$ait}: read return(); a present one calls and \
     * pushes its result (awaited; spec IteratorClose-for-await), \
     * absent pushes undefined — the break path only */ \
    X(OP_AFOR_BOOT, "AFOR_BOOT"), \
    X(OP_AFOR_NEXT, "AFOR_NEXT"), \
    X(OP_AFOR_WRAP, "AFOR_WRAP"), \
    X(OP_AFOR_CLOSE, "AFOR_CLOSE"), \
    X(OP_ITER_CLOSE_END, "ITER_CLOSE_END"), /*  the closer's verdict — pop the inner \
                          result/promise-or-marker; non-throw completion \
                          demands an Object (node's "Iterator result \
                          <v> is not an object"); a marker pops to a \
                          nop. b&1: throw completion (completion stands, \
                          a promise is marked handled, value dropped)  */ \
    /* the named function \
     * expression's body-scoped self-binding — locals[a] = the current \
     * frame's closure, at function entry (before the default-param \
     * prelude can reference the name) */ \
    X(OP_SELF_LOCAL, "SELF_LOCAL"), \
    /* — the private-element tier — \
     * a = the private member's unique id (a program-global counter; \
     * the hidden key is 0x01 + ascii(id)) */ \
    X(OP_INIT_PRIV_FIELD, "INIT_PRIV_FIELD"), /* [obj, val] -> own hidden data prop; push val */ \
    X(OP_GET_PRIV, "GET_PRIV"),      /* [obj] -> obj.#name (own hidden slot; the brand \
                         check: absent -> TypeError, node's exact text) */ \
    X(OP_SET_PRIV, "SET_PRIV"),      /* [obj, val] -> obj.#name = val; push val */ \
    X(OP_PRIV_IN, "PRIV_IN"),       /* [obj] -> own-slot existence (boolean) */ \
    X(OP_INIT_PRIV_ACCESSOR, "INIT_PRIV_ACCESSOR"), /* [obj, getV, setV] -> define/merge the own \
                         hidden accessor slot (M_UNDEFINED keeps the other \
                         side) — the per-construction private accessor */ \
    X(OP_INC_PRIV, "INC_PRIV"),      /* [obj] -> postfix ++/-- on #name: push old */ \
    X(OP_INC_PRIV_NEW, "INC_PRIV_NEW"),  /* [obj] -> prefix ++/-- on #name: push new */ \
                      /* both: a = private id, b = pool(who) | (dec ? 1u<<31 : 0) */ \
    X(OP_SET_CLASS_PRIV, "SET_CLASS_PRIV"), /* [cls, closure] -> the class FnProp side slot: \
                          a = mint index (source order, instance members), \
                          b = private id */ \
    X(OP_INIT_PRIV_FN, "INIT_PRIV_FN"), /* [this] -> install the a-th private fn member from \
                        the ctor's FnProp side slot (b: 0 = method -> \
                        hidden data slot, 1 = getter / 2 = setter -> accessor \
                        half); one shared closure per class (spec identity) */ \
    X(OP_INIT_PRIV_METHOD, "INIT_PRIV_METHOD"), /* [obj, closure] -> own hidden method slot (0x02 \
                             namespace): PutValue onto it throws per spec */ \
    X(OP_PARAM_BIND, "PARAM_BIND"), /* a = param index; frame.paramBound = a + 1: the parameter \
                    * environment's binding step for TDZ bookkeeping */ \
    X(OP_TDZ_LOCAL, "TDZ_LOCAL"),  /* a = slot, b = pool(name); push stack slot, or throw \
                    * ReferenceError "Cannot access '<name>' before \
                    * initialization" when the slot holds M_UNINITIALIZED \
                    * (lexical TDZ) or the frame hasn't bound it yet \
                    * (parameter TDZ) */ \
    X(OP_GEN_PSTART, "GEN_PSTART"), /* generator bodies: the end-of-parameter-prologue marker. \
                    * In the call-time ghost frame, park the captured window \
                    * (the prelude ran at call time); on a resumed drive, pop \
                    * the injected first-next() value and flow into the body */ \
    /* — the destructuring tier — */ \
    X(OP_ITER_STEP_UNDEF, "ITER_STEP_UNDEF"), /* no operands: peek; M_ITER_DONE -> pop + push \
                        * M_UNDEFINED (a spent iterator binds undefined, \
                        * never the marker); anything else stands */ \
    X(OP_REQ_OBJ, "REQ_OBJ"),   /* no operands: peek; M_UNDEFINED/M_NULL -> TypeError \
                     "Cannot destructure %s" (spec RequireObjectCoercible)  */ \
    X(OP_PAT_REST, "PAT_REST"),  /* a = $iter slot, b = $i slot: pop the source, push the \
                    * rest Array — fast (caller shows $iter == M_UNDEFINED): \
                    * get_index walk from b's number (strings step by code \
                    * point); protocol: drain next() until done */ \
    X(OP_JMP_IF_DONE, "JMP_IF_DONE"), /* a = absolute target, b = $i slot: if local b holds \
                    * the parser's done-parking (+Infinity), jump over a \
                    * pending IteratorClose — an exhausted pattern has \
                    * nothing to close */ \
    X(OP_INFER_FN_NAME, "INFER_FN_NAME"), /* a = slot, b = pool idx: if local slot holds a \
                    * function value whose name is empty (an anonymous \
                    * function definition bound per spec NamedEvaluation), \
                    * set its name to the pool string — the spec's \
                    * IsAnonymousFunctionDefinition + SetFunctionName law */ \
    X(OP_TO_PROPKEY, "TO_PROPKEY"), /* no operands: [key] -> ToPropertyKey(key) — the \
                    * object literal's computed key must coerce at the \
                    * key expression's position (spec 13.2.5 \
                    * ComputedPropertyName), not lazily at pair-mint \
                    * time after the value ran */ \
    X(OP_INFER_FN_NAME_TOP, "INFER_FN_NAME_TOP") /* b = pool idx: peek the top-of-stack value; \
                    * if it is a function value whose name is empty \
                    * (an anonymous function/class/arrow definition bound \
                    * per spec NamedEvaluation), set its name to the pool \
                    * string — the stack-top twin of OP_INFER_FN_NAME */ \
    , X(OP_CONST_ASSIGN_THROW, "CONST_ASSIGN_THROW") /* a = pool(name): raise a TypeError at \
                    * execution time — the engine-minted class-name \
                    * lexical binding's immutability (spec PutValue on \
                    * an immutable binding throws at runtime); the name \
                    * renders in the message */ \
    , X(OP_FORIN_KEYS, "FORIN_KEYS") /* a = coll slot: push the for-in enumeration array \
                    * (own integer indices ascending, then own strings in \
                    * creation order, per chain level most-derived first, \
                    * shadowed keys yielded once) */ \
    , X(OP_FORIN_HAS, "FORIN_HAS")  /* a = coll slot, b = absolute target: [key] — live \
                    * deletion skip: the key vanished from the whole \
                    * chain, so jump straight to the loop's update \
                    * instruction, body never runs */ \
    , X(OP_TMPL_SITE, "TMPL_SITE")  /* a = the program's template-site index: push the \
                    * (cached) frozen template object for the site — \
                    * cooked strings with undefined elements for \
                    * NotEscapeSequence escapes, indices enumerable, \
                    * length/raw non-enumerable, both arrays frozen, \
                    * 'raw' the raw lane (spec 13.2.8.4 \
                    * GetTemplateObject; the registry is per-realm, and \
                    * a mikro process is one realm) */ \
    , X(OP_SPILL_BASE, "SPILL_BASE") /* a = mode: the receiver of a parenthesized member \
                    * reference (spec Reference transparency, 13.2.14). \
                    * mode 0: TOS is the receiver (dot reads); \
                    * mode 1: TOS-1 is the receiver (bracket reads \
                    * [obj, key] on the stack). Copies the receiver to \
                    * vm->refBase, remembering vm->refDepth (its index); \
                    * the operand stack consumes as usual afterwards. \
                    * The enclosing ')' either undoes the spill with \
                    * OP_INSERT_REF (restoring [receiver, callee]) or \
                    * drops it silently */ \
    , X(OP_INSERT_REF, "INSERT_REF") /* undo OP_SPILL_BASE at the ')' of a parenthesized \
                    * reference whose next token consumes the receiver: \
                    * shift the stack above vm->refDepth right by one and \
                    * install vm->refBase there — the operand stack holds \
                    * [receiver, callee], the ordinary invoke layout */ \
    , X(OP_SUPER_BASE, "SUPER_BASE") /* push getPrototypeOf(the running closure's \
                    * [[HomeObject]]) — spec super evaluation; the \
                    * home's prototype chain is the lookup base for a \
                    * super reference */ \
    , X(OP_SUPER_GET, "SUPER_GET") /* a = pool name, b = mode (0=plain read, 1=keep \
                    * receiver for a following call/tag): stack \
                    * [this, base] -> [value] / [this, value]; the \
                    * property read fires accessors with receiver = \
                    * this (spec SuperProperty [Get]) */ \
    , X(OP_SUPER_SET, "SUPER_SET") /* a = pool name: [this, base, value] -> [value]; \
                    * receiver = this (spec PutValue through a super \
                    * reference: own data property created on the \
                    * receiver, accessors fire with receiver = this) */ \
    , X(OP_SUPER_INDEX_GET, "SUPER_INDEX_GET") /* b = mode (0/1 as above): [this, base, key] \
                    * -> [value] / [this, value] */ \
    , X(OP_SUPER_INDEX_SET, "SUPER_INDEX_SET") /* [this, base, key, value] -> [value] */ \
    , X(OP_SUPER_INC, "SUPER_INC") /* a = pool key, b = 1 for --, 0 for ++: \
                    * [this, base] -> [old value] (spec 13.4.4) */ \
    , X(OP_SUPER_INC_NEW, "SUPER_INC_NEW") /* a = pool key, b = 1 for --: \
                    * [this, base] -> [new value] */ \
    , X(OP_SUPER_INDEX_INC, "SUPER_INDEX_INC") /* b = 1 for --: [this, base, key] -> [old value] */ \
    , X(OP_SUPER_INDEX_INC_NEW, "SUPER_INDEX_INC_NEW") /* b = 1 for --: [this, base, key] -> [new value] */ \
    , X(OP_THROW_REF_SUPER, "THROW_REF_SUPER") /* throw ReferenceError "Unsupported reference \
                    * to 'super'" — the delete-super.x arm (spec: a \
                    * super reference cannot be deleted) */ \
    , X(OP_BIND_HOME, "BIND_HOME") /* a = frame-local slot holding the home object \
                    * (instance: the methods object; static: the ctor): \
                    * TOS is a closure minted for a class member — set \
                    * its [[HomeObject]] to the slot's value. TOS stays. \
                    * Only emitted right after an OP_CLOSURE for a \
                    * member the class declares */ \
    , X(OP_MINT_BRAND, "MINT_BRAND") /* a = pool base of number MValues (the declaration-site \
                    * private ids of this evaluation), b = count: mint a \
                    * private-name BrandNode for this class evaluation — \
                    * fresh runtime ids from the VM counter, parent = the \
                    * minting frame's pending brand node / enclosing unit's \
                    * chain — and make it the frame's pendingBrand (deviations §32: \
                    * brands are per class evaluation, not per declaration \
                    * site; tier). Only emitted when the class \
                    * declares at least one private name */ \
    , X(OP_END_BRAND, "END_BRAND") /* close the innermost brand mint scope: the frame's \
                    * pendingBrand resets to that node's parent (or null) — \
                    * nested class evaluations restore the outer scope */ \
    , X(OP_STASH_KEY, "STASH_KEY") /* a = pool name holding a string MValue: record it as \
                    * vm->refKey — the property key of a parenthesized \
                    * member reference's spill, for OP_DELETE_REF. Emitted \
                    * right after OP_SPILL_BASE at a dot-member terminal */ \
    , X(OP_STASH_KEY_STACK, "STASH_KEY_STACK") /* vm->refKey := stack TOS (not popped) — the \
                    * bracket-member counterpart of OP_STASH_KEY */ \
    , X(OP_DELETE_REF, "DELETE_REF") /* [operandValue] -> [bool]: consume a parenthesized \
                    * member reference spilled for an enclosing `delete` — \
                    * pop the (already evaluated) operand, delete \
                    * vm->refKey off vm->refBase, push the result (false \
                    * only for non-configurable own properties), clear \
                    * refBase/refKey. The enclosing ')' of a reference \
                    * whose next decision is `delete` emits this */ \
    , X(OP_CLEAR_REF, "CLEAR_REF") /* vm->refBase/refKey := M_UNDEFINED, refDepth := \
                    * UINT32_MAX (sentinel). The nullish short-circuit \
                    * path of an optional chain jumps to a landing pad \
                    * carrying this op when any member read inside the \
                    * chain spilled at compile time: the enclosing \
                    * parens' INSERT_REF/DELETE_REF then sees the \
                    * sentinel and no-ops (spec: the chain yielded \
                    * undefined — `(a?.b)()` is a TypeError, `delete \
                    * (a?.b)` is true) */ \
    , X(OP_MINT_SLOT, "MINT_SLOT") /* a = the fresh local's slot (== localCount at \
                    * emission): insert a TDZ (M_UNINITIALIZED) cell at \
                    * the frame's local boundary — the pending operand \
                    * region [localCount, sp) shifts up by one and sp \
                    * grows; open cells and the reference-spill index \
                    * relocate with their cells. Unit-entry mints push \
                    * the seed as an ordinary operand (sp == localCount); \
                    * an operand-position mint cannot — the cell is \
                    * inserted in place (fix) */ \
    , X(OP_TO_STRING, "TO_STRING") /* pop v; push ToString(v) (spec 7.1.17 — the \
                    * template-literal substitution coercion: \
                    * ToPrimitive(v, hint string) then the symbol-poison \
                    * TypeError) */ \
    , X(OP_POP_BELOW, "POP_BELOW") /* a = n: remove the n values directly beneath the \
                    * TOS value — […, x₁…xₙ, v] -> [v] — the logical- \
                    * assignment short-circuit drop of the assignment \
                    * context that sits under the value (encodes no \
                    * behavior beyond a stack shim) */ \
    , X(OP_GET_INDEX_KEEPKEY, "GET_INDEX_KEEPKEY") /* [obj, key] -> [obj, ToPropertyKey(key), value]: \
                    * the compound/logical-assignment bracket read that \
                    * keeps the coerced key for the paired SET_INDEX — \
                    * ToPropertyKey runs once (spec GetValue order: the \
                    * base's unreadability check first, exactly where \
                    * OP_GET_INDEX runs it), the caller reuses the key */
#define MIKRO_OP_ENUM(n, s) n
typedef enum {
    MIKRO_OPS(MIKRO_OP_ENUM)
} OpCode;

/* native-function marker on MFn.idx */
#define MFN_NATIVE 0x80000000u

typedef struct {
    uint8_t op;
    uint32_t a;
    uint32_t b;
} Instr;

/*
 * Function definitions: each function compiles to its own code + pool
 * (a Program unit). Closures are Lua-style: OP_CLOSURE captures cells for
 * the descriptor list at creation time; open cells point into the stack of
 * the creating frame and close (copy to the cell) when that frame returns.
 */
typedef struct Program Program;

typedef struct {
    uint8_t isLocal;  /* 1: stack slot in the frame where OP_CLOSURE runs;
                         0: an upvalue of the *enclosing* function */
    uint32_t index;  /* slot (local) or enclosing upvalue index */
    char* name;       /* owned; debugging and tooling */
} UpvalueDesc;

typedef struct {
    Program* code;   /* owned: this function's own Program unit */
    char* name;       /* owned; "" for anonymous */
    uint32_t nparams;
    uint32_t restSlot; /* slot of the rest parameter (an array local), or
                          UINT32_MAX when the function has none */
    uint32_t nUp;
    uint8_t isArrow; /* 1: capture this at creation (lexical this) */
    uint8_t isAsync; /* 1: calling it creates a promise; the body's return
                        fulfills it, an escape rejects it */
    uint8_t hasArgsSlot; /* 1: a hidden `arguments` binding follows the
                            params (every non-arrow function with parsed
                            params); the frame must reserve the slot */
    uint8_t usesArgs; /* 1: the body reads/writes `arguments` — call_function
                         materializes the strict-mode (unmapped) object into
                         the hidden slot; unused fns keep undefined there */
    uint8_t isDerivedCtor; /* 1: a class constructor with an `extends` clause —
                              its construct frames own a shared this-cell so
                              lexical arrows can run/reject super() per spec
                              (lexical-supercall family, s16) */
    uint8_t isClassCtor;   /* 1: any class constructor — a plain (non-new)
                              call throws TypeError, even via Function.call/
                              apply, per node (Class constructor X cannot be
                              invoked without 'new'). */
    uint8_t isMethod;      /* 1: a shorthand method / accessor / class
                              member — spec gives no own .prototype
                              (arrows have none either; generator methods
                              do). */
    uint8_t isGenerator; /* 1: calling it mints a generator object instead
                            of running the body ; the body's yields
                            compiled for real; OP_NEW refuses it */
    /* the source span of this function [spanStart, spanEnd) — byte
     * offsets into the root module's source (units are lazy: the toString
     * native re-decodes the slice on demand, rarely). The span includes
     * leading
     * modifiers (async/get/set/star), never `static`, and runs from the
     * first token to just past the closing brace / expression body. */
    uint32_t spanStart;
    uint32_t spanEnd;
    /* index of the first formal parameter carrying a default
     * (the spec's ExpectedArgumentCount — fn.length ends there);
     * 0xFFFFFFFF when no parameter defaults */
    uint32_t firstDefault;
    UpvalueDesc* up;
    /* the [[HomeObject]] mint kind — 0 = none, 1 = an object
     * literal's method/accessor (home bound at the literal's mint),
     * 2 = an instance member / base or derived constructor (home = the
     * class methods object), 3 = a static member (home = the class
     * constructor) */
    uint8_t homeKind;
} FnDef;

/* GetTemplateObject's per-site cache entry — see OP_TMPL_SITE */
#define TMPL_SITE_MAX 16
typedef struct TmplSite {
    MValue cooked[TMPL_SITE_MAX]; /* strings, or M_UNDEFINED for a
                                   * NotEscapeSequence element */
    MValue raw[TMPL_SITE_MAX];    /* always strings */
    uint32_t count;               /* number of segments (>= 1) */
    MValue cache;                 /* the minted template object, once */
} TmplSite;

struct Program {
    Instr* code;
    uint32_t codeCount;
    MValue* pool;
    uint32_t poolCount;
    FnDef* functions;
    uint32_t functionsCount;
    /* template-site registry (spec 13.2.8.4 realm.[[TemplateMap]]); the
     * process is one realm, so the table lives on the root Program and
     * OP_TMPL_SITE resolves against it from any unit */
    TmplSite* tmplSites;
    uint32_t tmplSiteCount;
    uint32_t tmplSiteCap;
    /* — the indices of the synthetic zero-argument
     * CreateDynamicFunction FnDefs (named "anonymous", no parameters,
     * empty body) appended at compile time; the family constructor
     * natives mint fresh closures from them (m_family_mint). 0xFFFFFFFFu
     * = absent */
    uint32_t familyMintGen;      /* function* anonymous(){} */
    uint32_t familyMintAsyncGen; /* async function* anonymous(){} */
    uint32_t familyMintAsync;    /* async function anonymous(){} */
    /* private-element ids: one per declaration site, program-global */
    uint32_t privIdCounter;
    /* the root program owns the module source (borrowed pointer — the
     * process keeps it alive for the one-shot run); every function's
     * span and every fn's toString slice index into it. Nested units
     * carry null */
    const char* src;
    size_t srcLen;
};

/*
 * Parses and compiles the Mikro program shape:
 *
 * object.method("..." ("," "..." )* )? ";"? // repeated until EOF
 *
 * Returns null after printing diagnostics on failure.
 */
Program* compile_program(const char* src, size_t len);

/* engine/dump.c — the `--dump` disassembler (main.c calls it once) */
void m_dump_program(Program* prog);

#endif
