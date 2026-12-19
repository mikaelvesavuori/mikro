# process.spawnSelf — mikro re-execs itself, under limits

`process.spawnSelf(scriptPath, options?) -> Promise<SpawnResult>`

A single, narrow primitive: mikro may start **a new mikro process**
of the same binary, running a different script, under hard resource
limits, and report back how it went. Nothing else was widened —
`node:child_process` still refuses, `execFile` does not exist, and no
other binary can ever be executed.

It exists for exactly one reason: MolnOS (and anything shaped like it)
runs tenant code in a fresh process per invocation. Per-invocation
isolation needs a fork; mikro's single-binary design refused one.
This is the smallest possible door through that wall — the operator,
and nobody else, opens it.

## The opt-in (the whole security model)

```sh
MIKRO_ALLOW_REEXEC=1 mikro server.mjs
```

Without `MIKRO_ALLOW_REEXEC=1` in the environment, `spawnSelf` throws:

```text
Error: ERR_MICRO_UNSUPPORTED: process.spawnSelf requires
MIKRO_ALLOW_REEXEC=1 (operator opt-in)
```

There is no partial mode, no per-call token, no JS-readable way to
enable it. The check happens in the native, before anything is
allocated or forked. If you do not opt in, the primitive does not
exist for your process.

## The contract

```js
const result = await process.spawnSelf('/abs/path/worker.mjs', {
  memoryMb: 256,   // RLIMIT_AS for the child (default 256; 0 = don't set)
  cpuSec: 10,      // RLIMIT_CPU  (default 10;        0 = don't set)
  wallMs: 10000,   // wall clock; SIGKILL to the group on expiry
                   //             (default 10000;       must be ≥ 1)
  nofile: 64,      // RLIMIT_NOFILE (default 64;       0 = don't set)
  cwd: '/tmp/job', // chdir in the child (default: inherit)
  env: [           // child environment (default: inherit the parent's)
    'MOLNOS_JOB_DIR=/tmp/job',
    'MOLNOS_ARTIFACT=/tmp/job/artifact.mjs',
  ],
});
```

- `scriptPath` — one argument, no argv after it. The child is invoked
  as `mikro <scriptPath>` and nothing else.
- `env` entries must be `KEY=VALUE` strings (non-empty key), at most
  255 entries / 32 KiB total. The child receives **exactly** that
  environment — nothing leaks from yours unless you pass it through.
  Omit `env` to inherit.
- The child gets its own process group, stdio detached to
  `/dev/null` (set `MOLNOS_DEBUG_CHILD=1` to keep them, for local
  debugging), `RLIMIT_AS`/`RLIMIT_CPU`/`RLIMIT_NOFILE`, and an
  `execve` of the resolved own executable — `/proc/self/exe` on Linux,
  the `_NSGetExecutablePath` result on Darwin. Never a PATH lookup,
  never a shell.
- `MIKRO_ALLOW_REEXEC` is not visible to the child unless you pass it
  in `env` (an explicit `env` fully replaces the child's environment;
  a child that should never re-spawn must not see it). When you omit
  `env`, the child inherits yours, opt-in included.

## The result

```js
{
  exitCode: 0 | null,   // null iff the child died by signal
  signal: 9 | null,     // the signal number (e.g. 9 = SIGKILL), else null
  timedOut: false,      // true iff the wall-clock deadline fired
  wallMs: 7,            // parent-measured wall time (monotonic)
  maxRssKb: 4144,       // ru_maxrss (Linux: KB; Darwin bytes, normalized to KB)
  userCpuMs: 1,         // ru_utime
  sysCpuMs: 1,          // ru_stime
  memoryLimitEnforced: true | false | null
  // false on Darwin (RLIMIT_AS is unsupported there — EINVAL, reported
  //   honestly, the child runs uncapped), true elsewhere when a cap was
  //   requested, null when you passed memoryMb: 0
}
```

Numbers are never byte-pinned across runs; semantics are (see
`test/reexec-gate/driver.sh`).

## What it is not

- Not `child_process`. `spawn` and `execFile` remain
  `ERR_MICRO_UNSUPPORTED`; this primitive will never grow argv,
  arbitrary binaries, shells, pipes, or cwd-dependent resolution.
- Not a sandbox escape. The child is the same mikro binary under its
  same profile — no eval, no new modules, no ambient authority beyond
  the environment you hand it and the limits you declare.
- Not a supervisor replacement. Reaping, the process group and the
  wall clock are enforced in-process (the event loop stays alive
  until the child is reaped), but *policy* — what may run, with what
  limits, for how long — belongs to the caller.
- Not a thread pool. CPU-bound work scales by starting more mikro
  processes; this primitive is how they start.

## The syscall surface

The static-musl census pins grow by design: `clone`, `setpgid`,
`wait4`, `prlimit64`, `kill`, `dup3`, `readlinkat`, `rt_sigprocmask`
(see `test/syscall-census/pinned-aarch64.txt`; the x86_64 pin is
regenerated on real iron in CI — on mismatch the job uploads the
regenerated pin as the `census-pin-x86_64` artifact, not just a log
dump). The seccomp/landlock whitelist
generated from the pin now includes them — any further addition to
this file is a code review.

## The law it amends

mikro's one-shot process law — boot once, run one bundle, exit — is
unchanged per process. spawnSelf adds that the *next* one-shot process
may be started by mikro itself. Every process still boots exactly
once and exits exactly once; there is no VM re-entry, no embedding, no
double-life for any static.
