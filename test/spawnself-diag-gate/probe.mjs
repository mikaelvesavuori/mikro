// one spawnSelf with a deliberately broken cwd (a deterministic
// pre-exec failure) — the parent must see exitCode 125 (chdir-specific) and the child
// must name the failing step + errno on stderr (never a silent 126)
const dir = process.argv[1].replace(/probe\.mjs$/, "");
const r = await process.spawnSelf(dir + "child-ok.mjs",
  { cwd: "/definitely-not-a-real-dir-xyz", wallMs: 5000, memoryMb: 64 });
console.log("result:", JSON.stringify(r));
