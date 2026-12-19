# Host quirks — field notes for code that runs on mikro

Provenance: integration notes from the MolnOS Core port (December 2026,
mikro 0.1.3), filtered against the source and re-verified against the
shipped binary on macOS arm64. Entries marked *(probed)* were
re-checked with the real binary; the rest cite their source sites and
are as reliable as the code they name. When this file and the code
disagree, the code wins — fix this file in the same commit.

Nothing here is profile law. Deliberate divergences live in
[deviations.md](deviations.md), each with a pin; this file exists
because those notes were what actually bit, not because they are
contracts. If a bug you hit is not listed here and not in the
deviations index, that is a bug — file it.

## Absent names

*None of the field-note absences survive December 2026:*

- **`console.debug` exists** (since December 2026). `debug` aliases
  `log` — stdout, same format law — exactly like Node. (It was absent,
  `console.debug` threw `TypeError: undefined is not a function`; the
  absence was an omission, not a design.)
- **`process.execPath` exists** (since December 2026). The resolved
  own binary path (`/proc/self/exe` on Linux; the
  `_NSGetExecutablePath` + `realpath` law on Darwin — the same
  resolution `spawnSelf` uses, via `host_self_path` in
  `src/leaf/host.h`). A boot-time constant; undefined only when the
  path is unresolvable (never on the supported platforms).

## The HTTP surface

- **Inbound header names are lowercased at parse** *(source: `src/io/net.c`
  `parse_head` — every `A`–`Z` is shifted `+32` while the name is
  copied)*. `req.headers["Content-Type"]` is `undefined`; always read
  lowercase. As with Node's server — but worth pinning against,
  because anything that builds case-sensitive lookups silently misses.
- **Body `data`/`end`/`close` events are delivered at listener-registration
  time** (`src/io/net.c` `native_req_on`). mikro buffers the full
  request body before dispatch, so buffered events are delivered
  synchronously, in `data`/`end`/`close` order, exactly once per
  listener, *inside the `req.on()` call*. A listener registered after
  the handler's synchronous prologue still fires — immediately, at
  registration. Node's interleaving arrives later in the turn;
  for the listener shapes bundles emit the two are observably
  equivalent, which is the whole argument for the design. Deviations
  §23 carries this under "registration-time body events".
- **Microtasks drain at handler end** (`m_jobs_drain` after every
  loop callback — `src/io/net.c`, `src/io/loop.c`). A promise
  continuation chained inside a handler runs before the loop makes
  any further move: there is no implicit tick boundary between your
  handler returning and its `.then` chain running.

## process

- **`process.env` is a boot-time snapshot** (`src/engine/vm-boot.c`).
  The environ is copied into a plain object once, at boot; `setenv` is
  never called anywhere, so JS writes to `process.env.X` do not reach
  the real environment, and there is no way to re-read it live.
  Two consequences that bite:
  - read-modify-write of an env var inside mikro is invisible to any
    child process spawned via `process.spawnSelf` **with an explicit
    `env` list** (only what you pass through); and to a child spawned
    with env inherited, which passes the *C* `environ`, not the
    snapshot.
  - Code that expects Node's live-view semantics (write, re-read,
    see the write) works on the snapshot, but code that expects the
    OS to observe the write (a later `getenv` anywhere) never does.
  Deviations §23; [deviations.md](deviations.md).
- **`process.argv`** is `[runtime, bundle, ...args]` — `argv[1]` is
  the bundle path *as passed* on the command line (not resolved).

## Bundles (single-file esbuild output)

- **`import.meta.url` is `'file://' + argv[1]` in every module of a
  bundle** *(probed; `src/engine/vm.c` `OP_IMPORT_META`)*. One shared
  metas object per process, `url = "file://" + argv[1]` verbatim.
  Consequences:
  - The classic `if (import.meta.url === pathToFileURL(process.argv[1]).href)`
    "am I the main module" guard misfires — *every* inlined module
    sees the same url, so every module believes it is the entry. In a
    bundled world that guard is meaningless.
  - The url is not realpath-normalized; a relative bundle argument
    yields a relative-looking url.
  - Use an explicit entry marker instead: an env var
    (`MIKRO_ENTRY`), a boolean export the entry flips before importing,
    or a separate tiny entry bundle. Deviations §25.

## Limits, honestly reported

- **`RLIMIT_AS` is unenforceable on Darwin** — `setrlimit` fails
  `EINVAL`, the child boots uncapped, and `spawnSelf` reports
  `memoryLimitEnforced: false` rather than pretending. On Linux the
  cap is real. See [spawn-self.md](spawn-self.md).
- **`RLIMIT_CPU` works on both platforms** — the child dies by signal
  with the wall clock still on the table (`timedOut: false`). Which
  signal is kernel policy: `SIGXCPU` (24) on Darwin, `SIGKILL` (9) on
  Linux — mikro sets `rlim_cur == rlim_max`, and Linux delivers SIGKILL
  once both expire. Pinned semantically in `test/reexec-gate` (signal
  ∈ {9, 24}, `timedOut: false`). A `wallMs`-expired looper reports
  `signal: 9, timedOut: true` — on Linux the two are both signal 9, and
  only `timedOut` tells them apart; do not collapse them.

## Templates — what the field note got wrong

- **"`String.raw` breaks on backticks inside it" does not reproduce on
  0.1.3** *(probed, every shape)*. Escaped backtick inside the
  template, a backtick via `${"`"}` substitution, nested templates —
  all byte-identical to Node 26 output. If you hit a real break, send
  the reproducer; until then treat the report as a misdiagnosis.
- **Found while probing — a real bug, since fixed:** `typeof` followed
  *directly* by a tagged template with a bare-identifier tag was a
  `SyntaxError` in mikro and valid in Node:

  ```js
  const x = typeof tag`tpl`;   // was: SyntaxError. now: "object".
  ```

  The `typeof` bare-name fast path (`src/engine/compile.c`) compiled
  `typeof tag` as a reference-read and left the template to error out;
  the fix routes a tagged-template successor to the general path.
  Pinned in `test/tagged-templates.js`. (Member-expression tags always
  worked; `void`/`delete` worked; the parenthesized operand was the
  workaround.)

## GC and allocation shape

- **Collection happens at batch boundaries, never mid-callback**
  (`src/engine/gc.c`, `gc_safe_point` callers: end of every loop
  iteration in `m_loop_run`, after every nextTick job, and — since the
  fix — after every promise-lane reaction, `m_jobs_drain`). Consequences
  for long synchronous stretches:
  - A handler that allocates a lot without crossing an event-loop
    boundary keeps every byte it allocates until it returns; a 30-pass
    × 20 000-object decode measured ~800 MB RSS transiently in a single
    request. Node scavenges mid-loop; mikro does not. If the machine is
    under memory pressure, the kernel SIGKILLs the process and *nothing*
    is printed — the "binary is simply gone" signature, no stack, no
    stderr, no response.
  - The fix for that shape is a yield every N iterations
    (`for … { if (i % 5 === 0) await new Promise(r => setTimeout(r, 0)); … }`):
    each yield is a batch boundary and a collection. Handlers that do
    I/O already cross batch boundaries and collect naturally.
  - Microtask chains (`await`s) collect per reaction; nextTick collects
    per tick. An `await` does **not** stop a runaway synchronous stretch.
- **Mikro collects more coarsely than V8 — do not read low heap as
  leak-free, nor high transient RSS as a leak.** After a yielding burst,
  `process.memoryUsage().heapUsed` drops to near-zero while RSS stays
  high: the slab arena recycles wholesale and keeps the pages. Freed
  slabs are reused, not returned to the OS.

  *(Field note: a report of "silent process death right after heavy
  allocation, intermittent" was root-caused to boot-intrinsic GC slab
  singletons being unrooted — any collection could recycle their slab
  and leave the family prototypes (`%MapIteratorPrototype%` & co)
  dangling over reused memory, throwing `Iterator next is not a
  function` or corrupting walks into SIGSEGV. Fixed by rooting the
  family singletons in `vm.c`/`modules.c`/`io/fetch.c`/`io/timer.c`/
  `io/ws.c`; the kill/reap path itself was audited clean — the SIGKILL
  lands on the child's process group, never the gateway's.)*
