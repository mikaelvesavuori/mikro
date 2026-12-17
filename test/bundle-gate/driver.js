// bundle gate — appended to the vendored pikodb.mjs (its export block is
// stripped) and run through mikro. Round-trips a record through the real
// code path: constructor → start (lock + load) → validate → commit to
// disk (atomic write + rename + fsync) → read back in the same process
// → close (flush + unlock) → reopen from disk in a fresh database
// instance → read back again (proves the manifest and table files
// actually written). Output is diffed byte-for-byte.
const dir = "build/pikodb-gate-db";
async function main() {
  const db = new PikoDB({ databaseDirectory: dir });
  await db.start();
  const table = db.table("users");
  const ok = await table.write("alice", { name: "Alice", n: 42 });
  console.log("write:", ok);
  const v = await table.get("alice");
  console.log("get:", JSON.stringify(v));
  console.log("size:", await table.size());
  console.log("keys:", JSON.stringify(await table.keys()));
  await db.close();
  const db2 = new PikoDB({ databaseDirectory: dir });
  await db2.start();
  const v2 = await db2.table("users").get("alice");
  console.log("after reopen:", JSON.stringify(v2));
  console.log("after reopen size:", await db2.table("users").size());
  await db2.close();
}
main().catch((e) => {
  console.log("FATAL:", e && e.message ? e.message : String(e));
});
