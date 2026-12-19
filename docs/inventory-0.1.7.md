# The gap inventory — what bundles actually trip on

Provenance: assembled December 2026 after two live downstream reports
(the MolnOS twin work and the filesystem `{mode}` fix) flushed out two
silent divergences in one week (v0.1.6). Sources: the deviation index,
the supported-API table, the exclusion list of record, the t262 baseline
reasons, and a ~70-probe behavioral sweep of the 0.1.6 binary on macOS
arm64, plus export-key diffs of every builtin module against the Node 26
oracle. Items marked *(probed)* were verified against the shipped binary;
the rest cite their sources of record.

Honesty note: everything here is fixable or addable in principle; the
exclusion list is the only hard wall, and nothing in bucket A or B touches
it. `crypto.createSign` and friends are "budget a phase", not "an
afternoon".

## Status — 0.1.7 (in development)

Bucket A items A1–A10 all landed in the 0.1.7 working tree: `path.basename/
parse/format` (byte-identical to Node 26, 20+ probes), the full `process`
boot constants (`platform`/`arch`/`version`/`argv0`/`ppid`/`versions`),
`chdir`/`uptime`/`hrtime`/`umask` + `exitCode` honored at script end
(`process.exit(n)` still short-circuits inside the native), the `os` batch
(`tmpdir`/`homedir`/`cpus`/`networkInterfaces`/`availableParallelism`/
`endianness`/`type`/`release`/`version`/`machine`/`userInfo` + `EOL`/
`devNull`), the `console` batch (`assert`/`time`/`timeLog`/`timeEnd`/
`count`/`countReset`/`table`/`group*`/`trace`/`clear`/`dir`), `Buffer.alloc`,
the `fs` fd-level face (`openSync`/`readSync`/`writeSync`/`closeSync`/
`fstatSync`/`realpathSync`/`lstatSync`/`mkdtempSync`/`symlinkSync`/
`readlinkSync` + promises twins + `fs.constants`), `net.isIP`/`isIPv4`/
`isIPv6`, `http.STATUS_CODES`/`METHODS`, `events.once`, and the
`AbortSignal` global + `timeout()` (flipping the signal fails any in-flight
fetch bound to it — `AbortError`, measured ~150 ms on a hung peer),
`performance.now`/`timeOrigin`, and `hrtime`. `process.exitCode` now sets
the script-end exit status. Node's leading-zero separator refusal law was
verified and pinned. A8's `events.on` (async-iterator face) is deferred —
no async-generator minting from C yet; `addAbortListener` deferred with
it. A9's `.any` deferred (no signal-event listener infra; fetch is
boolean-abort based). Contract bugs 1–4: all fixed (supported.md rows
rewritten; B1 implemented; process silent absence closed; the "things
bundles import" corpus row `test/compat-additions.js` is in the corpus).
A5 leftovers (zero own props / no `Buffer.prototype` link on instances)
and `fs.constants`/`constants` content notes stay documented, not faked.

## Bucket A — high impact, small work (the 0.1.7 tier)

- **A1 `path.basename` undefined** *(probed)* — `extname`/`dirname` exist;
  `basename` does not. Add `basename`, `format`, `parse`.
- **A2 The `process` global is missing the basics** *(probed)* — present:
  `argv, env, exit, kill, pid, execPath, cwd, spawnSelf` (and,
  undocumented, `exitCode` and `memoryUsage`). Missing: `platform`,
  `arch` (silent wrong-branch bug — reads `undefined`, never throws),
  `version`, `versions`, `uptime()`, `hrtime()`, `ppid`, `argv0`,
  `chdir()`, `umask()`. Doc gap: `exitCode`/`memoryUsage()` undocumented.
- **A3 `node:os` exports only 7 names** *(probed)* — missing `tmpdir()`,
  `homedir()`, `cpus()`, `networkInterfaces()`, `availableParallelism()`,
  `EOL`, `devNull`, `endianness()`, `type()`, `release()`, `version()`,
  `machine()`, `userInfo()`, `constants`.
- **A4 `console` is five methods** *(probed)* — `debug, error, info, log,
  warn`. Missing: `assert`, `time`/`timeEnd`/`timeLog`, `count`/`countReset`,
  `table`, `group`/`groupCollapsed`/`groupEnd`, `trace`, `clear`, `dir`.
- **A5 `Buffer.alloc` missing** *(probed)* — `Buffer.from`/`allocUnsafe` exist;
  `alloc` does not. (Also noted, not blocking: mikro's Buffer instances
  reflect zero own properties and do not have `Buffer.prototype` as their
  proto — working but un-introspectable.)
- **A6 `node:fs` is missing the fd-level face** *(probed)* — present: the
  14 sync names + `promises`. Missing: `openSync`/`readSync`/`writeSync`/
  `closeSync`/`fstatSync`, `realpathSync`, `lstatSync`, `mkdtempSync`,
  `symlinkSync`/`readlinkSync`, `fs.constants`. Fiber: a whole sync fd API
  family — atomic-write, lockfile, temp-file patterns all use it.
- **A7 `node:net.isIP`/`isIPv4`/`isIPv6` missing** *(probed)*; also
  `http.STATUS_CODES` and `http.METHODS` (constant tables, validation and
  logging shapes).
- **A8 `events.once`/`events.on` missing** *(probed)* — await-style
  single-event helpers; `addAbortListener` noted, deferred.
- **A9 `AbortSignal` global absent — the docs promise it** *(probed)* —
  `AbortController` exists; the signal object works; but
  `'AbortSignal' in globalThis` is false and `AbortSignal.timeout(…)` /
  `.any(…)` are unreachable. `supported.md` says "Works, differs — No
  `.timeout` static", which is false; it is a bare ReferenceError. Install
  the existing internal signal class as the global + `timeout`/`any`, or
  re-write the doc row. Add the statics.
- **A10 `performance.now()` missing** *(probed)* — the `perf_hooks` global
  is absent. Timing is in benchmarks, tests and libs. Trivial clock native;
  add `now()` and `timeOrigin`.

## Bucket B — real gaps, moderate effort, decide deliberately

- **B1 The numeric-literal blind spot — `0o600`, `0b101`, `1_000_000`**
  — **implemented in 0.1.7.** `0o`/`0b` (uppercase prefixes included) and
  `_` separators lex per the ECMA-262 NumericSeparator law: separators
  may appear only between digits of the same base; malformed shapes
  (`1__0`, `1_`, `0x_1`, `0o178`, leading-`0` with separator, `.5_`) are
  loud SyntaxErrors, byte-class-matching node's refusals. Bare fractions
  (`.5`) restored to legal. Legacy `0N` stays refused; BigInt suffixes
  stay refused (BigInt is absent by design). t262 in-slice ratchet
  re-run; corpus row `literals`/`bare-frac` pins both engines.
- **B2 `crypto` missing key derivation and signing** *(probed)* — present:
  `createHash/createHmac/createCipheriv/createDecipheriv/scryptSync/
  randomBytes/randomFillSync/randomUUID/getRandomValues/timingSafeEqual`.
  Missing: `hkdf(Sync)`, `pbkdf2(Sync)`, `randomInt`, `getHashes`,
  `constants`. Bigger: `createSign`/`createVerify` (RS256/ES256 JWT
  verification in bundled services) — OpenSSL API surface, budget a phase.
  `crypto.subtle` is out of scope.
- **B3 `util` exports exactly one name** *(probed)* — `format`. Missing
  with real demand: `inspect` (mikro owns a renderer for console — exposing
  it is near-free), `isDeepStrictEqual`, `parseArgs` (CLI parsing — the
  MolnOS-twin use case), `types`, `inherits`, `debuglog`,
  `stripVTControlCharacters`.
- **B4 `url`/`path`/`buffer` extras** — `url.URLPattern` (moderate),
  `url.domainToASCII/Unicode`, `url.urlToHttpOptions` (trivial),
  `path.posix`, `path.matchesGlob`, Buffer `isUtf8`, `blob`/`File`.
- **B5 Process/diagnostic extras** — `process.resourceUsage()`,
  `process.cpuUsage()`, `process.availableMemory()`, `process.title`,
  `process.emitWarning()`, `process.getBuiltinModule`.
- **B6 `global` alias** — node aliases `global` to the global object; one
  line in the boot globals pass; some bundles still reach for `global.x`.
- **B7 `WebSocket` global** — node 22+; mikro has an internal ws client
  (`src/io/ws.c`) but exposes no constructor. Moderate; surfacing is
  mechanical, parity story is new.

## Bucket C — deliberate exclusions: never "fix"

Eval family and WebAssembly, `new Function`, BigInt, Proxy/Reflect,
`Intl`/`Temporal`, Atomics/SharedArrayBuffer, `DisposableStack`,
require/CJS, node streams (`http.request`/`http.get` client side — fetch
is the client story), `node:test`, `node:worker_threads`, TLS-in-binary
(`MIKRO_HTTPS_MAP` is the answer), `class X extends Array` at definition
(species carriers on shipped built-ins excepted), RegExp lookbehind /
named groups / `v` and `d` flags / multi-digit backrefs, proper tail
calls, `yield*` in async generators (refused pending a measured bundle —
the one negotiable line in the t262 baseline), Annex-B
`__lookupGetter__`/`__lookupSetter__`, sloppy mode, `with`. The profile
is the product; changing any of these is a profile decision, never a
bugfix.

## Contract/doc bugs to fix regardless

1. `supported.md`: the AbortSignal row is false (A9); `exitCode` and
   `memoryUsage()` are undocumented real surface.
2. The lexer refusals for `0b`/`0o`/separators (B1) — **resolved by
   implementing them**; the cuts no longer exist.
3. `process.arch`/`platform`/`version` silent absence is worse than a loud
   error — silent-wrong-branch is the one bug class the profile refuses
   everywhere else.
4. A canonical "things bundles actually import" corpus row (the
   fs-mode pattern) would trip this class of omission in CI.

## Suggested order

**0.1.7** = bucket A + the contract/doc fixes + B1. **0.2.0** = B2–B6,
with the census as arbiter ("what does the next package actually import").
B7 and the signing/subtle faces need profile discussion, not commits.
