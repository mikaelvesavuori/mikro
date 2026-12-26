# Engine invariants

The rules a contributor must not learn the hard way. Each invariant
names its source sites. This file is reference, not history: it tracks
the code as it is. Where it and the code disagree, the code wins and
this file is out of date — file that as a bug.

The source tree is tiered; [modules.md](modules.md) carries the
layering law and the one-line map of every module.

## Object & GC invariants

- **Never memset a GC-node header.** `GcNode` is `type + link`; the sweep's trace classifies on `type`. A whole-struct memset zeroes it and the sweep traces a plain object as something else. Write fields individually. (`engine/gc.c`, `leaf/gc.h`.)
- **Exact roots only.** The GC does no conservative stack scanning; every live root is an explicit field: `VM.importMeta`, `VM.topAwaitRoot`, the `MConn` table, static GC roots registered at boot. An unlisted reference is a use-after-free waiting for the eager-mode tests to notice. (`engine/vm.h`, `engine/gc.c`.)
- **The flat-object law.** Objects are value+accessors inline — no hidden classes, no shape transitions. Attribute bits (writable/ enumerable/configurable) live in a lazy `idxAttrs` side table per object. Arrays are flat stores; non-index named writes go through the named side-table. (`engine/object-internal.h`, `engine/obj-*.c`.)
- **Symbol keys are identity-hashed.** Own symbol slots hash by identity (`m_key_hash`/`m_key_eq`), never by content. (`engine/object.c`.)
- **The template registry is a realm law, not a call-site cache.** `OP_TMPL_SITE` resolves against `Program.tmplSites` on the root program; the realm mints each site once per source position (`OP_INSERT_REF` restores the `[receiver, callee]` invoke layout for a reference-typed call or tag after spilling the receiver to `VM.refBase`). String.raw and the tagged-template object law mint engine-baked frozen objects only — never userland shapes. (`engine/vm.c` `OP_SPILL_BASE`/`OP_INSERT_REF`, `engine/object.c` `m_template_mint`, `engine/compile.c` postfix arms.)
- **The named side-table law.** An array's `length`/`raw` and a template's `length`/`raw` are own properties that are absent from the flat index model — they live in a per-array `named` MValue table consulted by every own-property read/write/define/delete and by `Object.keys`/`for-in`/`Object.getOwnPropertyNames` (the indices stay fast-path). Write/define/delete refuse with node's exact texts. (`engine/obj-array.c`, `engine/vm.c`.)

## Codegen & frame invariants

- **The home reserve law.** A class/literal member's `[[HomeObject]]` slots (`homeInstSlot`/`homeClsSlot`) are **reserved at unit entry** (right after parameters bind, `reserve_home_locals`) — never declared mid-expression. mikro locals live on the current stack: a mid-expression `declare_binding` re-labels pushed operand slots as locals, so a class evaluated inside an operand stack (`console.log(new (class{}))`) corrupted its frame. The entry slots always sit above the argument slots and below every body operand. (`engine/compile.c`.)
- **The peephole fuser operand law.** `OP_AWAIT`, `OP_YIELD` and `OP_YIELD_STAR` carry **two** pc operands (resume point + return thunk). Both are in the fuser's guard set and the renumber pass — or a fusion landing on the thunk strands the state machine mid-frame. (`engine/compile.c` peephole section.)
- **The MSuspend dance.** Awaiting captures the frame: window copy, handler rebase, upvalue re-open into `openUpvalues`, GC marking of the parked frame, the `isEntry`/entry-continuation flag. A top-level `await`ed promise that otherwise has no referrer is held alive by `VM.topAwaitRoot` for exactly this reason. (`engine/vm.c` `suspend_capture`/`m_suspend_resume`.)
- **The handler-chain law.** `try`/`finally` compile to a hidden wrapper invoked with the enclosing `this`; `return`/`break`/ `continue` directly inside `finally` are compile-time errors (the wrapper would swallow them). A `finally` wrapper compiles async iff its body awaits (`sawAwait`), and every async dispatch awaits the wrapper's result. (`engine/compile.c` finally tier.)

## The super machinery

- **Homes are minted per closure.** `FnDef.homeKind` — 1 = object literal member/accessor, 2 = instance member / constructor (home = the methods object), 3 = static member (home = the class constructor), 4 = inherit (arrows and finally-trampolines mint no own home; `OP_CLOSURE` copies the enclosing fn's home). Non-method closures mint `home = M_UNDEFINED`. `fn_homekind` reads `vm->root->functions[idx].homeKind` for every bind decision — no runtime side table. (`engine/compile.c` FnDef; `engine/vm.c` `fn_homekind`.)
- **The home slots are populated once per class** right after `OP_MAKE_CLASS[_EXT]` runs (`OP_DUP_GET_PROP "prototype"` + stores): instance members bind against the methods object (`homeInstSlot`), static members and static-block/private-static-initializer closures against the constructor (`homeClsSlot`). A method's home is set at closure mint; the instance field initializers ride the ctor's own home (they compile inline in the ctor frame).
- **`[[GetPrototypeOf]]` is one truth** (`m_next_proto_value`): object receivers read their `proto` slot (or the own fn-typed `__proto__` wire slot, which represents a function-typed [[Prototype]]); function receivers answer — in order — `dynParent` (the runtime retarget), the mint-time `fnProto` link (class extends / kind ctors), the closure's family face, else `fnStratumFP` (%Function.prototype%). Every consumer (`getPrototypeOf`, `instanceof`, `for-in`, the super base resolution, the statics chain walks) shares it.
- **The statics chain walks check current-node-then-hop** (spec own-first) and never serve the five synthesized-face names (`prototype`/`name`/`length`/`caller`/`arguments`) — a receiver's own virtual face always wins OrdinaryGet. (`engine/vm.c` `name_is_synth_face`.)
- **`new.target` threads through construct frames.** `OP_NEW` seeds `Frame.newTarget` with the callee; `super` inherits it. The instance's prototype comes from the outermost new-expression's target (spec OrdinaryCreateFromConstructor once per chain) — not from each link's own methods object. (`engine/vm.c` `call_function`, `do_super_call`.)
- **The family-mint synthesis's synthetic program is deliberately leaked** — the family FnDefs copied into the root Program's function table point at its nested units; freeing it walked freed memory at the next GC roots pass. Leaked on purpose (one-shot process). (`engine/compile.c` `prog_append_family_mints`.)

## The `u` engine and the @@-methods

- **Code point is the `u`-mode atom, never the byte or the unit.** Under `u`, `unit_width_u` and the wire walk both operate on whole code points (the WTF-8 wire carries every unit verbatim; the u-mode decoder joins a well-formed lead/trail pair into one code point at read time). Literals mint `n->cp` at parse (folded when `i`); class atoms, ranges, negated classes (complement over `[0, 0x10FFFF]`) and builtins are sorted `cp` range lists with fold closure at build (`rc_fold_close`) — and the subject side re-folds at match (`rx_fold`): build-close alone missed astral folds, subject-fold alone loses negated rejection of folded members. (`engine/regex.c`.)
- **`\p{…}` membership rides generated UCD tables, not ICU.** `tools/gen-unicode-properties.js` probes the running node for every property's membership (byte-true to the oracle by construction) and parses UCD 17.0.0 `CaseFolding.txt` for the C+S single-code-point folds (no full folds, ever). The `u`-mode `\s` is White_Space − U+0085 + U+FEFF — node-true, and the non-`u` mode matches the same set (documented in the profile). (`src/engine/unicode_tables.h`, `tools/gen-unicode-properties.js`, `engine/regex.c`.)
- **The internal slot drives the compile; `Get` drives the decisions.** `regexp_flags_word` decodes the hidden `\x01rw` slot (the `[[OriginalFlags]]` analog), while the spec's `Get(global)` / `Get(unicode)` reads (accessor-firing, shadow-honoring — `face_get_flag`) drive the `@@match/@@replace/@@search/@@split` global loop, the AdvanceStringIndex width and the `lastIndex` walk. The sticky anchor is internal-slot-only in both. Faces mint their source/flags/booleans as prototype accessors over the hidden slots — `defineProperty` shadows win the Get path, and plain assignments against the getter-only accessors throw the strict-universe TypeError. (`engine/obj-regexp.c`.)
- **`RegExp.prototype[@@match/@@replace/@@search/@@split]` exist and are the spec's shared algorithm**, extracted from the String arms (which dispatch `GetMethod(@@…)` first, spec-true), planted symbol-keyed on the shared proto after the registry loop. The sticky split anchors per position and misses advance a code point; an empty match exactly at both cursors (e == p) skips and advances; a match starting at end-of-subject terminates undrawn; the size-0 law is `[]` on a hit, `[""]` on a miss. (`engine/obj-regexp.c`.)
- **lastIndex write-backs go through a throwing spec-Set.** Raw stores never threw, so a `defineProperty`'d read-only `lastIndex` was silently ignored. The write-back law rides `regexp_set_lastindex`: accessor pairs fire (setter call, this = the face), read-only own data props throw the strict-universe TypeError, anything else creates. (`engine/obj-regexp.c`.)

## The per-evaluation private-name brand law

- **Brands are per class evaluation, not per declaration site.** The bytecode carries the declaration-site id (a program-global ordinal from `Program.privIdCounter`, minted by `scan_class_privates`), but it is a resolution key, never a hidden key. `OP_MINT_BRAND` (emitted right before the ctor's `OP_CLOSURE` when the class declares ≥1 private name; a/b point at pool numbers — the declaration ids) mints a `BrandNode` at class-evaluation time: fresh runtime ids from `vm->privBrandCounter` (seeded 0x10000000 so they never alias a declaration id), parent = the frame's pending node or the enclosing unit's chain — the nested/outer evaluation scope. `OP_END_BRAND` restores the parent (nested evaluations nest correctly). (`engine/compile.c`, `engine/vm.c`.)
- **Every closure minted in a class-eval window binds the evaluation's node.** `OP_CLOSURE` sets `fn->brands` — `frames[].pendingBrand` when the mint happens inside a class evaluation (members, key thunks, static blocks, static-field/FK_INIT thunks, the ctor itself), else the minting unit's chain (the arrow lexical-inheritance law, mirroring the `home` law). Bound trampolines carry no chain — unwrapping yields the target closure, whose chain is the answer. (`engine/vm.c`.)
- **Private ops resolve declaration id → runtime id** via `brand_rt`: nearest-first over the frame's pending node (the inline `OP_INIT_PRIV_FIELD` sequence runs in the eval frame, so this scope is consulted first) or the running closure's chain. Unresolvable is a loud engine `m_fatal`, never a wrong answer. The hidden-key wire format is unchanged (`\x01/\x02/\x03` + ascii(runtime id)). (`engine/vm.c`.)
- **Interrupted evaluations cannot leak brands.** `m_throw`'s unwind clears `pendingBrand` on dying frames; the catch frame's pending drops too (an escaped class evaluation is dead, so its node must never bind closures minted after the catch). Lexical nesting restores through the node `parent` link. (`engine/vm.c`.)
- **BrandNodes hold no MValues** (ids and counts only) — the GC never sees them; they are heap-allocated and immortal, bounded by the number of private elements minted per class evaluation, the same policy as the program's fn table among other immortal tables. (`engine/vm.c`.)

## The WTF-8 wire

- **The matcher's wire is WTF-8; I/O keeps the WHATWG law.** The `m_string_wtf8` re-encode keeps every 16-bit unit's own encoding — a well-formed pair is two back-to-back 3-byte encodings, an unpaired half one 3-byte encoding; no EF BF BD is ever minted for the matcher. Console/fs/net/JSON-indent/TextEncoder keep `m_string_utf8` (lone surrogates → EF BF BD — node-true at the boundary). (`engine/value.c`.)
- **The u-mode decoder joins a well-formed pair at read time.** `rx_cp_at` decodes an ED lead immediately followed by ED trail into one code point (6 bytes); `unit_width_u` scans 6 bytes likewise; the pattern parser pair-joins likewise under u. Non-`u` atoms match byte sequences as-is — unit semantics, byte-for-byte. (`engine/regex.c`.)
- **`m_string_slice_units` owns the unit slicing.** The WHATWG decoder expands a surrogate encoding into 3 FFFD units, which corrupted every capture span over a lone-surrogate subject; the offset map counts one unit per sequence (4-byte → 2). The helper owns exec captures, the @@replace ``$&/$`/$'/$NN`` pieces and the fn-replacer args. (`engine/value.c`, `engine/obj-regexp.c`.)
- **Mid-pair `lastIndex` under /u coerces back to the pair start for the search** — `from_lastindex_units` (read/write of `lastIndex` never re-aligns; only the search start back-coerces; write-back stores the match end in units), wired into the drives path, the sticky `re_exec_replace` arm and the y-arm of re_exec_match. (`engine/obj-regexp.c`.)

## The RegExp face tier

- **Faces carry hidden slots, never plants.** `\x01rw` (flags word — the `[[OriginalFlags]]` analog) and `\x01rs` (source — the `[[OriginalSource]]` analog) live in hidden own slots; `lastIndex` is the one planted leaf (writable, non-enum, non-configurable). source/flags/global/ignoreCase/multiline/dotAll/sticky/unicode/ hasIndices are non-writable, configurable prototype accessors (`MREG_REGEXP_FACE_GETTERS` — 9 natives) RequireInternalSlot'd to the brand hidden key. The intrinsic `%RegExp.prototype%` identity answers the spec fallback (source → `(?:)`, flags → `""`, booleans → undefined); any other object throws (node byte-true). The flags getter is the spec exception: it reads the eight semantic props through Get (user shadows fire incl. redefined hasIndices/ unicodeSets) and joins `d g i m s u v y` — never the internal slot. `getOwnPropertyNames(/a/g)` → `lastIndex`; the tag → `[object RegExp]` (brand-key walk). (`engine/obj-regexp.c`, `engine/vm.c`.)
- **The internal readers use the hidden word; the spec's Get always fires the accessors.** `face_rx_word` feeds compile/exec/toString/ inspect/clone (the OriginalFlags law); `face_get_flag` is a full Get + ToBoolean; @@matchAll/@@split take flags from `Get("flags")` + ToString (spec); the toString/inspect/clone siblings take the OriginalFlags join. Duck-typed `{source, flags: "..."}` plain objects keep the narrow duck-type extension via `face_rx_word_of` (faces use the hidden word). (`engine/obj-regexp.c`.)
- **RegExpExec honor.** `Get(R, "exec")` — a resolve to the registry's intrinsic entry (identity compare, `m_fn_is_intrinsic_regexp_exec`) takes the compiled-wire fast path; otherwise the user exec is called and its result interpreted per protocol (Object-or-null → TypeError). Shared by @@replace/@@split/@@search/@@match/@@matchAll, String.prototype.matchAll and the RegExpStringIterator — unit positions thread per result for @@replace (ixOut); @@search rides a SameValue save/zero/restore. (`engine/obj-regexp.c`, `engine/vm.c`.)
- **@@matchAll + the iterator.** `\x01rt` brand, `[[Done]]` latch, single result for non-global regexes, code-point advance on empty matches under u. `%RegExpStringIteratorPrototype%` chains to `%IteratorPrototype%` — own `next` + `Symbol.toStringTag` "RegExp String Iterator", `@@iterator` self-ref. String.prototype `.matchAll`: IsRegExp → Get("flags") + RequireObjectCoercible + g-substring check before `GetMethod` — node-true order. SpeciesConstructor minted with `(rx, flags-string)`. (`engine/obj-regexp.c`, `engine/vm.c`.)
- **The ctor identity law.** `RegExp(R)` — NewTarget undefined + patternIsRegExp + flags undefined + SameValue(Get(R, "constructor"), %RegExp%) — returns R itself (Get fires accessors; abrupts propagate; the @@match-truthy fake pattern returns itself too; a flags argument of any kind breaks identity). Non-face @@match patterns mint from `Get("source")`/ `Get("flags")` — an undefined Get is the spec's absent case (source `(?:)`, flags `""`), never the string "undefined". The pattern→source conversion rides the full ToString law (user toString fires; a Symbol throws TypeError). (`engine/obj-regexp.c`.)
- **mre_validate "Nothing to repeat" (Annex B, node-probed).** A quantifier-shaped `{` (`{n}`/`{n,}`/`{n,m}`) at atom start or after an atom is "nothing to repeat" — never a literal; a non-shaped `{` after an atom is the literal `{`. (`engine/regex.c`.)
- **OrdinarySet own data shadow.** An own data prop now shadows an inherited accessor for assignment (spec OrdinarySet with the attributes preevaluated); assignment to a non-writable own data prop throws the strict-universe TypeError; a fresh own slot on a non-extensible receiver throws. (`engine/vm.c`.)

## I/O & event-loop invariants

- **One poller.** Only `io/loop.c` touches kqueue/epoll. Every other tier consumes `MLoopEvent` batches; every loop callback is (a) a microtask boundary and (b) a settler that resumes suspended bodies. (`io/loop.c`.)
- **The fd→consumer demux law.** Inbound events dispatch by fd: a known `MConn` goes to its client-vs-server live path; an **unknown fd** is offered to `m_fetch_body_ready` (the fetch streaming-body tier); everything else is discarded. An MConn owns (GC-roots) its response; teardown happens at end-of-framing, cap overflow, or GC. (`io/net.c`, `io/fetch.c`.)
- **The band law.** Any corpus row that arms timers must keep its fire times ≥10 ms apart from every other root timer's fire times; inner tails ride their host's band. `tools/corpus-band-lint.py` statically proves this for the corpus; an unprovable shape fails loudly.

## Value & string invariants

- **f64 everywhere.** Every number is a double; NaN is a tag. No BigInt anywhere — every arithmetic site assumes it. Adding BigInt means re-dispatching every operator, not bolting on a new type.
- **MString is UTF-16 code units.** `length` and indexing are units; iteration (`for-of`, spreads, `Array.from`) is code-point truth per spec. Every I/O boundary converts (`m_str_utf8dup`, `m_string_utf8`; paths, headers, bodies). Regex subjects ride `WireSubject`: byte engine + `m_utf8_offset_map` for unit offsets. Lone surrogates encode as 3-byte UTF-8 internally and sanitize to U+FFFD at the stdout writer.
- **`rand` is the rng.** `Math.random` is libc `rand` — per-run deterministic, not cryptographic; corpus rows must not depend on it or on wall-clock time.

## The one-shot process law

A mikro process boots exactly once, runs one bundle, and exits: every
mutable static is therefore **boot state** — the GC graph
(`engine/gc.c`), the native registry segments (`engine/vm.c`), the
intrinsic prototype singletons, the @@-symbol identities, the loop's
fd/conn tables (`io/*.c`). That is a design law, not an accident, and
it is enforced by `tools/statics-census.py` (in CI and `make verify`):
every static that carries runtime state — seeded
(`= 0`/`= NULL`/a fn-ptr arm/no seed) or stored through — must be
enumerated in the tool's CENSUS with a one-line *why*; a literal,
never-written table (the native-entry registries) needs no entry. Both
directions fail loudly: an unlisted state static is a design event to
review, and a census entry nothing detects is stale and trips the lint
— the include-lint allowlist lesson applies forever. Consequences: no
`VM` re-boot, no embedding into a host loop, and any "make this
re-entrant" request means changing this law first, not editing
individual statics.

**The one narrow exception:** `process.spawnSelf` (the
`MIKRO_ALLOW_REEXEC=1` opt-in) forks the process and `execve`s the own
binary with a different script — so a deployment may run *several*
one-shot mikro processes per operator intent, each booting exactly one
bundle and exiting exactly once. The law is unchanged per process; what
the exception adds is that the child is started by mikro itself, under
hard limits (RLIMIT_AS/CPU/NOFILE, process group, wall-clock SIGKILL),
with rusage reported to the parent. It never re-enters a live VM and it
never runs twice. Pre-exec failures carry distinguishable exit codes —
121 `setpgid` (process group), 122 `RLIMIT_AS`, 123 `RLIMIT_CPU`,
124 `RLIMIT_NOFILE`, 125 `chdir`, 127 `exec` — and the parent surfaces
them verbatim as `exitCode` (never signal 127-class ambiguity: the
child died *before* doing any work, which is what a supervisor needs to
distinguish "refused" from "crashed").

## Conformance apparatus

- **MIKRO_GC_EAGER** forces eager weak-death delivery (`engine/gc.c`) — the mode the WeakRef/FinalizationRegistry pins use; without it, death is observed only at sweep time.
- The corpus, the parity gates and the vendored test262 ratchet — the two lanes and what "conformant" means — live in [testing.md](testing.md).

## The strict-universe reserved-word law

mikro is a module-universe runtime — every file is a module, so the
module-grammar reserved set applies at every binding position, and the
strict FutureReservedWords apply everywhere (mikro has no sloppy mode).
`is_reserved` (`engine/compile.c`) enumerates the set: the core
keywords, `implements interface package private protected public
static yield await import export` (the strict + module-grammar set),
`eval`/`arguments` as bindings, the always-reserved `enum debugger
with in`. Function/class names, parameters incl. rest and destructuring
targets, catch bindings, for-in/for-of heads, hoisted redeclarations,
and member-name dispatch arms refuse a reserved name at compile time
with `SyntaxError: '%s' is reserved`. `is_read_reserved` is the
read-variant: `eval`/`arguments` read as ordinary identifiers (the
function's implicit `arguments` binding resolves; at the top level they
flow to the spec's runtime ReferenceError — never a compile-time trip
for reads). `debugger;` parses as a no-op statement (no host hook; the
word stays reserved as a binding).

## House rules for engine work

1. Every law ships as: probe → pin (corpus/gate) → deviation entry (if it's a deliberate divergence) — or it doesn't ship.
2. ASan is the floor: `make asan` runs on every push in CI and on every ship (`make verify`); per edit it rides the dev lane (`make dev` — `--check` + corpus byte-diff + corpus-pin, [testing.md](testing.md)) instead.
3. No silent anything. If the engine can't do it, it throws with a text that names the tier; if it's boundary-classed, the baselines say so.
