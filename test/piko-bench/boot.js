// piko-bench boot — appended to the vendored pikodb.mjs. The process
// spawn is timed from outside tools/piko-bench.py (perf_counter around
// the subprocess); this file is the workload: boot, one durable write,
// one read, close. Prints only the deterministic transcript.
import { rmSync } from "node:fs";
const DB = "build/piko-bench-db";
rmSync(DB, { recursive: true, force: true });
const db = new PikoDB({ databaseDirectory: DB }); // write-through default
await db.start();
const t = db.table("bench");
await t.write("boot", { ok: true });
console.log("boot", JSON.stringify(await t.get("boot")));
await db.close();
rmSync(DB, { recursive: true, force: true });
