await process.spawnSelf("test/reexec-gate/child-ok.mjs", { wallMs: 1000 });
console.log("unreachable");
