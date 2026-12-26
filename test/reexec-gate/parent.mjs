// reexec-gate — the spawnSelf battery (mikro re-execs itself under limits).
// Output is deliberately platform-normalized: rusage numbers vary, so only
// semantics are printed; the driver pins those.
const dir = process.argv[1].replace(/parent\.mjs$/, "");
const ok = await process.spawnSelf(dir + "child-ok.mjs", { wallMs: 2000, memoryMb: 64, env: ["MOLNOS_PROBE=ok"] });
console.log("ok:", ok.exitCode, ok.signal, ok.timedOut, typeof ok.maxRssKb, typeof ok.memoryLimitEnforced);
const fail = await process.spawnSelf(dir + "child-fail.mjs", { wallMs: 2000, env: ["MOLNOS_PROBE=fail"] });
console.log("fail:", fail.exitCode, fail.signal, fail.timedOut);
const loop = await process.spawnSelf(dir + "child-looper.mjs", { wallMs: 300, env: ["MOLNOS_PROBE=loop"] });
console.log("loop:", loop.exitCode, loop.signal, loop.timedOut);
// mid-run crash: work happens, then the child dies by uncaught exception —
// exit 1, no signal, not the wall clock
const crash = await process.spawnSelf(dir + "child-crash.mjs", { wallMs: 2000, env: ["MOLNOS_OUT=" + process.env.MOLNOS_GATE_OUT + ".crash"] });
console.log("crash:", crash.exitCode, crash.signal, crash.timedOut);
// RLIMIT_CPU: the child burns CPU past cpuSec and is killed by the kernel,
// not by the wall clock — signal death, not timedOut. Signal number is
// kernel policy: 24 (SIGXCPU) on Darwin, 9 (SIGKILL) on Linux.
const burn = await process.spawnSelf(dir + "child-looper.mjs", { wallMs: 15000, cpuSec: 1, env: [] });
console.log("cpu:", burn.exitCode, burn.signal, burn.timedOut);
await process.spawnSelf(dir + "child-writer.mjs", { wallMs: 2000, env: ["MOLNOS_PROBE=writer", "MOLNOS_OUT=" + process.env.MOLNOS_GATE_OUT] });
console.log("writer: done");
process.exit(0);
