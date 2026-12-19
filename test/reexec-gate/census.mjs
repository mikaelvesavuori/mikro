// census.mjs — the syscall-census battery for spawnSelf. One happy-path
// roundtrip, one nonzero exit, one wall-clock-killed looper: exercises
// fork/rlimit/wait4/kill from both parent and (traced) child.
const dir = process.argv[1].replace(/census\.mjs$/, "");
await process.spawnSelf(dir + "child-ok.mjs", { wallMs: 2000, memoryMb: 64, env: [] });
await process.spawnSelf(dir + "child-fail.mjs", { wallMs: 2000, nofile: 32, env: [] });
await process.spawnSelf(dir + "child-looper.mjs", { wallMs: 200, env: [] });
console.log("census-reexec: done");
process.exit(0);
