# The deviation index

The map from deviation to ground truth, so that finding everything a
deviation touches takes one minute instead of one spelunking session.

Rules of the map:

- `§N` is the stable deviation numbering kept for cross-references. The exclusion list of record is [the exclusion list in README.md](../README.md#what-mikro-doesnt-run).
- **Pins** are named where they exist as corpus files. Everything is additionally covered by the parity gates (`make test`) and the in-slice test262 windows (`make t262`), which fail on any unexplained regression.
- Every deviation gets a test asserting the *documented* behavior. If you find a behavior that differs from Node without a row here, that is a bug — file it.

## The standing five (engine-shape deviations)

| § | name | source sites | pins |
|---|---|---|---|
| 1 | UTC-only `Date` | `engine/obj-date.c`, `io/net.c` (HTTP dates) | slice |
| 2 | RegExp conservative subset with loud parse-time rejects | `engine/regex.c`, `engine/lex.c` | ✔ `test/regex.js`, `test/regex-replace.js` |
| 3 | no `Intl` | absence — the global is never installed (`src/host.c`) | slice |
| 4 | `Function.prototype.toString` — the real law: exact source slice; natives print `[native code]` shapes | `engine/vm.c` (`native_fn_toString`), `engine/compile.c` (span capture) | ✔ `test/fn-to-string.js`, `test/coverage-laws.js` |
| 5 | `.stack` is engine-defined | `engine/vm.c` | slice |

## The tiers (§6–§35)

| § | tier | source sites | pins |
|---|---|---|---|
| 6 | tagged templates are **in-profile** (refusal removed) | `engine/compile.c`, `engine/vm.c` | ✔ `test/tagged-templates.js` |
| 7 | `for-of` over a non-iterable runs zero times | `engine/vm.c` (`OP_FOR_*`) | slice |
| 8 | `for-of`/`for-in` heads require a declaration keyword (`let`/`const`/`var`); a bare `for (i of x)` is a static reject | `engine/compile.c` (static reject) | `--check` |
| 9 | per-iteration binding environments | `engine/compile.c` | slice |
| 10 | destructuring patterns; code-unit vs code-point indexing | `engine/compile-pattern.c`, `engine/vm.c` | ✔ `test/patterns.js`, `test/rest.js`, `test/computed-keys.js` |
| 11 | library boundaries (JSON, `replace`, ASCII fold, `Math.random`) | `engine/obj-*.c`, `engine/value.c`, `src/host.c` | ✔ `test/lib.js`, `test/stdlib.js`, `test/json-replacer.js`, `test/json-raw-json.js` |
| 12 | classes: fields, static blocks, private names, `super` (shipped), `new.target` loud | `engine/compile-class.c`, `engine/vm.c` | ✔ `test/classes.js`, `test/inheritance.js`, `test/super.js`, `test/private-names.js`, `test/private-brand-per-eval.js` |
| 13 | exceptions tier; `return` in `finally` is a static error | `engine/compile.c`, `engine/vm.c` (handler chain) | ✔ `test/exceptions.js`, `test/finally-close.js` |
| 14 | regex tier detail (classes, folds, literal parse) | `engine/regex.c`, `engine/lex.c` | ✔ `test/regex.js` |
| 15 | Map/Set iteration rides the intrinsic iterator protocol; deleting the entry the cursor just read ends the walk early (V8 continues) | `engine/obj-mapset.c`, `engine/vm.c` | ✔ `test/objects.js` |
| 16 | operators (`?.`, `??`, `in`, `void`) | `engine/compile.c`, `engine/vm.c` | ✔ `test/optional-call.js` |
| 17 | dependency tier: `Date`/`String`/`Number` globals, `NaN` | `src/host.c` | ✔ `test/globals.js` |
| 18 | the async tier — promise ordering, the await tick, top-level await exit-13 | `engine/vm-async.c`, `engine/obj-promise.c` | ✔ `test/async.js`, `test/async-order.js`, `test/microtasks.js`, `test/tla-forever.js`, `test/async-return-adoption.js` |
| 19 | bundle tier: static imports only; `fs/promises` settles inline | `src/modules.c`, `engine/compile.c` | ✔ `test/modules.js` |
| 20 | service-bundle tier: super/ctor faces, runtime RegExp ctor, `**`/bitwise, `setInterval` | `engine/vm.c`, `engine/regex.c`, `engine/compile.c` | ✔ `test/pow.js`, `test/bitwise.js`, `test/interval.js`, `test/inheritance.js` |
| 21 | `for-in` order, rest parameters, `URL`/URI surface, `node:os` | `engine/compile.c`, `engine/vm.c`, `runtime/url.c`, `src/modules.c`, `io/*.c` | ✔ `test/forin.js`, `test/rest.js`, `test/url.js`, `test/uri.js`, `test/os.js` |
| 22 | crypto/Buffer/events: `Buffer` is its own value kind — typed arrays are distinct (shipped) | `engine/obj-buffer.c`, `crypto/*.c`, `runtime/events.c` | ✔ `test/buffer.js`, `test/crypto.js`, `test/typed-arrays.js`, `test/events.js`, `test/sha-vectors.js` |
| 23 | network tier: buffered responses by default; **live progressive responses** under the write-then-return law (a handler that writes without calling `end()` switches the response to forced chunked + `Connection: close` — the no-resume law; writes that land after the handler returns go frame-per-write on loop turns, the SSE pattern; a user-set `Connection` header wins over the forced close; `Content-Length`/`Transfer-Encoding` combined with live writes is a loud refusal — chunked or nothing); **dispatch anchor law**: the dispatch's response object is rooted across the handler and the post-handler jobs drain through a dispatch-lifetime ghost slot (`sDispatchGhosts`), not only the conn-level anchor — `res.end()` may synchronously destroy the conn (`connection: close`), which drops the conn-level anchors while the drain still dereferences the response (SIGSEGV under load, fixed with a deterministic eager-GC regression gate); registration-time body events; `process.env` snapshot | `io/net.c`, `src/host.c` | mikroserve gate (+streamed-fixture row) + bundle gate + sse gate (`make test`) |
| 24 | fetch: loop-integrated client, settle-at-head law — 16 in-flight exchanges, overflow parks in a 64-entry FIFO queue (the 30 s overall deadline counts from the call, AbortSignal works while parked, `Promise.all` fan-outs work); completed bodies move to a GC-managed stash on the Response so unconsumed bodies pin no slot; `text()`/`json()`/`arrayBuffer()` always settle a real promise (node's body-face law); `arrayBuffer()` resolves to a mikro `Buffer` (its own value kind, `.length`, `Buffer.isBuffer` true), not a real `ArrayBuffer`; `http://` only (https rides `MIKRO_HTTPS_MAP`); ≤5 redirects | `io/fetch.c`, `io/httpsmap.c` | fetch gate + async-fetch gate + fetch-queue/overflow/stash gates (`make test`) |
| 25 | `import.meta`, `process.argv`, literal-only dynamic `import` | `src/modules.c`, `engine/vm.c` (`OP_IMPORT_BUILTIN`) | ✔ `test/imports.js` |
| 26 | `node:dns`: blocking, `resolveMx` only | `io/dns.c` | dns gate (`make test`) |
| 27 | inclusive stdlib statics | `engine/object.c`, `engine/value.c`, `src/host.c` | ✔ `test/stdlib.js`, `test/symbols.js` |
| 28 | Array-family spec truths: real holes, generic receivers | `engine/obj-array.c` | ✔ `test/arrays.js`, `test/array-holes.js` |
| 29 | async iteration: the request-queue tier — `for await`, async generators, the FIFO | `engine/vm-async.c`, `engine/compile.c` | ✔ `test/async-generators.js`, `test/patterns.js`, `test/iterator-close.js` |
| 30 | the weak-edges tier: `WeakRef`/`FinalizationRegistry`; containers keep conservative entries (keys live while the container does) | `engine/gc.c` | ✔ `test/weakref.js` |
| 31 | the regex expansion: flags `m`/`s`/`y`/`u` with the full `lastIndex` law, lookahead with persisting captures, single-digit backrefs, `\p{…}` property escapes (UCD 17.0.0), full Unicode case mapping, `u`-mode grammar, `RegExp[Symbol.*]` methods, `u`-mode `.flags` accessor faces | `engine/regex.c`, `engine/unicode_tables.h`, `engine/obj-regexp.c` | ✔ `test/regex.js`, `test/regex-unicode.js`, `test/regex-matchall.js`, `test/regex-wtf8.js` |
| 32 | the out-of-profile tiers: static-refusal texts stay mikro's; generator-guarded generator shapes; console wrap past 128 chars; call-site callee source render; operand-position named class expressions | `engine/compile.c`, `engine/obj-*.c`, `engine/value.c` | ✔ `test/fuzz-laws.js`, `test/strict-reserved.js` |
| 33 | `node:readline` — the line-mode slice: `createInterface({input: process.stdin, output})`, `question`/`prompt`/`setPrompt`/`getPrompt`/`close`, `line`/`close` events, the async iterator, a 30-entry history, the EOF unterminated tail line (delivered to `line` listeners and the iterator, never to a pending question). Lines split on `\n`, `\r` and `\r\n`; input decodes utf8 unless `setEncoding` picks latin1/hex/base64 (utf16le splits on the raw `\n` byte). `input` must be `process.stdin` — foreign streams refuse with `ERR_MIKRO_UNSUPPORTED` (mikro has no node streams). Regular-file stdin (not pipes) is read whole at registration and replayed at the first loop turn — pipes and TTYs stream. No `keypress` events, no cursor/editing/history navigation, no `emitKeypressEvents` (terminal extras are out; the kernel's canonical tty line discipline provides backspace on a real tty) | `io/stdin.c`, `io/readline.c` | ✔ `test/readline-gate/` |
| 34 | the `node:fs/promises` FileHandle surface: `read`/`write` (Buffer and string forms, positional `pread`/`pwrite` — node's `{bytesRead, buffer}` / `{bytesWritten, buffer}` shapes) and `stat` — every form rides the exact fd semantics of `readSync`/`writeSync`/`fstatSync`; closed handles reject `{code: 'EIO'}`. No `createReadStream`/`createWriteStream` (the node streams API is exclusion law) and **no line-streaming for files**: bounded positional reads are the supported idiom for growing files — read in windows, split in JS. `FileHandle.read` requires a `Buffer` (TypedArrays/DataViews refuse with a TypeError, unlike Node, which accepts them). `writeFile(data)` is the supported form (no options object) | `src/modules.c` | ✔ `test/fs-handle.js` |

| 35 | `String.prototype.localeCompare` — no collation tables are carried; the comparison is the engine's canonical string order, UTF-16 code units, case-sensitive, locale-independent — exactly the order mikro's default `Array.prototype.sort` uses (`m_string_less`). The `locales`/`options` arguments are accepted and ignored (there is no locale to choose). This is the same order ASCII/ISO strings sort in everywhere; mixed-case names sort differently than under ICU's default (capitals first). The spec's canonical-equivalence clause is not met: canonically equivalent but not code-unit-identical strings (NFC vs NFD, "o\u0308" vs "ö") compare unequal. `normalize`/`isWellFormed` remain absent — the names do not exist | `engine/obj-string.c` (`native_locale_compare`), `engine/value.c` (`m_string_less`) | ✔ `test/locale-compare.js` |

## Reading this with the t262 windows

The boundary class in both in-slice windows is profile law — every
boundary row that corresponds to a row above is the profile doing its
job, not a test the engine fails. The ratchet
(`tools/t262-baseline.py`, baselines in `test/t262/`) fails the build
on any unexplained regression. The baselines carry a per-family reason;
grep them.

## How this index stays true

- Every entry here has a pin (✔) or rides the gates. A pin disappearing is a bug — restore it, don't rewrite around it.
- `make test` re-runs the corpus and all gates; `make t262` the two windows; `tools/claims-check.py` the public-number claims.
- Entries retire, never rot: when a deviation is fixed, strike the row, move the pin.
