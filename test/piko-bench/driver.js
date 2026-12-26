// piko-bench — appended to the vendored pikodb.mjs (its export block is
// stripped), exactly like the bundle gate. Two output channels:
//
// stdout the functional transcript — deterministic, byte-diffed
// between node and mikro by tools/piko-bench.py (the gate)
// stderr timing lines only — compared numerically, never diffed
//
// The phases isolate the tiers PikoDB actually exercises:
// micro JSON/regex/sha256 over a real 200-record table file
// deferred the in-memory write path (commitDelay batches, no I/O)
// get the hot read path (in-memory Map via the queue machinery)
// writethrough the default config: whole-table serialize + writeFile
// + rename per write (I/O-bound, O(N) growth)
// reopen lock + manifest load + table parse + gets + one flush,
// per fresh instance (the restart path)
//
// The hash input is synthesized without timestamps: records embed
// Date.now() at write time, so hashing file content would differ
// legitimately between runtimes (caught live by the byte-diff).

import { rmSync, statSync, readFileSync } from "node:fs";

const DB = "build/piko-bench-db";
const err = (l) => console.error(l);

function timed(name, ops, t0) {
  const ms = Date.now() - t0;
  err("TIMING " + name + " ops=" + ops + " ms=" + ms.toFixed(1) +
      " perop_us=" + ((ms * 1000) / ops).toFixed(2));
}

const valFor = (i) => ({
  name: "user-" + i,
  active: i % 2 === 0,
  score: (i * 7) % 1000,
  tags: ["a", "mod-" + (i % 9)],
  note: "x".repeat(40)
});

function rm() {
  rmSync(DB, { recursive: true, force: true });
}

async function phaseMicro() {
  mkdirSync(DB, { recursive: true });
  const db = new PikoDB({ databaseDirectory: DB, commitDelay: 50 });
  await db.start();
  const t = db.table("bench");
  for (let i = 0; i < 200; i++)
    await t.write("k" + i, valFor(i), i % 5 === 0 ? { ttl: "30d" } : undefined);
  await db.close();
  const file = readFileSync(DB + "/bench");
  console.log("micro-warm", file.length);
  const text = file.toString("utf8");

  let t0 = Date.now();
  const K_JSON = 2000;
  for (let k = 0; k < K_JSON; k++) {
    const parsed = JSON.parse(text);
    if (parsed.records.length !== 200) throw new Error("bad parse");
  }
  timed("json-parse-200rec", K_JSON, t0);

  t0 = Date.now();
  const K_STR = 1500;
  let acc = 0;
  for (let k = 0; k < K_STR; k++) {
    const s = JSON.stringify(JSON.parse(text));
    acc += s.length;
  }
  console.log("json-roundtrip-len", acc);
  timed("json-roundtrip-200rec", K_STR, t0);

  t0 = Date.now();
  const K_RE = 400000;
  const re = /^(\d+(?:\.\d+)?)(ms|s|m|h|d)$/;
  let hits = 0;
  for (let k = 0; k < K_RE; k++) {
    const m = "12.5m".match(re);
    if (m && m[1] === "12.5" && m[2] === "m") hits++;
  }
  console.log("regex-hits", hits);
  timed("regex-ttl", K_RE, t0);

  t0 = Date.now();
  const K_HASH = 80000;
  const htext = JSON.stringify({ rec: valFor(3), pad: "y".repeat(170) }).slice(0, 256);
  let h = "";
  for (let k = 0; k < K_HASH; k++)
    h = createHash("sha256").update(htext).digest("hex").slice(0, 16);
  console.log("hash", h, htext.length);
  timed("sha256-256b", K_HASH, t0);
  rm();
}

async function phaseDeferredWrite() {
  const db = new PikoDB({ databaseDirectory: DB, commitDelay: 50 });
  await db.start();
  const t = db.table("bench");
  const N = 10000;
  const t0 = Date.now();
  let ok = 0;
  for (let i = 0; i < N; i++) {
    const r = await t.write("k" + i, valFor(i), i % 5 === 0 ? { ttl: "1h" } : undefined);
    if (r) ok++;
  }
  timed("write-deferred-10000", N, t0);
  await db.close();
  const bytes = statSync(DB + "/bench").size;
  console.log("deferred-written", ok, "file", bytes);
  rm();
}

async function phaseGet() {
  const db = new PikoDB({ databaseDirectory: DB, commitDelay: 50 });
  await db.start();
  const t = db.table("bench");
  for (let i = 0; i < 200; i++) await t.write("k" + i, valFor(i));
  await db.close();

  const db2 = new PikoDB({ databaseDirectory: DB, commitDelay: 50 });
  await db2.start();
  const t2 = db2.table("bench");
  const M = 200000;
  const t0 = Date.now();
  let got = 0;
  for (let i = 0; i < M; i++) {
    const v = await t2.get("k" + (i % 200));
    if (v && v.name === "user-" + (i % 200)) got++;
  }
  timed("get-200-hit", M, t0);
  const misses = await t2.get("nope");
  console.log("got", got, "miss", JSON.stringify(misses));
  const hitSample = await t2.get("k7");
  console.log("sample", JSON.stringify(hitSample));
  await db2.close();
  rm();
}

async function phaseWriteThrough() {
  const db = new PikoDB({ databaseDirectory: DB }); // commitDelay 0: write-through
  await db.start();
  const t = db.table("bench");
  const N = 250;
  const t0 = Date.now();
  for (let i = 0; i < N; i++) await t.write("k" + i, valFor(i));
  timed("write-through-250", N, t0);
  const bytes = statSync(DB + "/bench").size;
  console.log("write-through-file", bytes);
  await db.close();
}

async function phaseReopen() {
  rm();
  const db = new PikoDB({ databaseDirectory: DB, commitDelay: 50 });
  await db.start();
  for (let i = 0; i < 250; i++)
    await db.table("users").write("u" + i, valFor(i));
  for (let i = 0; i < 250; i++)
    await db.table("events").write("e" + i, valFor(i));
  await db.close();

  const K = 25;
  const t0 = Date.now();
  let cycles = 0;
  for (let k = 0; k < K; k++) {
    const d = new PikoDB({ databaseDirectory: DB }); // write-through per write
    await d.start();
    const u = d.table("users");
    for (let i = 0; i < 20; i++)
      await u.get("u" + ((i + k) % 250));
    await u.write("u" + k, valFor(9999 + k)); // flush per write
    await d.close();
    cycles++;
  }
  timed("reopen-cycle-25", K, t0);
  const fin = new PikoDB({ databaseDirectory: DB, commitDelay: 50 });
  await fin.start();
  console.log("reopen-cycles", cycles, "size", await fin.table("users").size());
  await fin.close();
  rm();
}

async function main() {
  await phaseMicro();
  await phaseDeferredWrite();
  await phaseGet();
  await phaseWriteThrough();
  await phaseReopen();
  console.log("bench-done");
}
main().catch((e) => {
  console.log("FATAL:", e && e.message ? e.message : String(e));
  throw e;
});
