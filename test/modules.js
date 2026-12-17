import { existsSync, mkdirSync, readdirSync, writeFileSync, readFileSync,
         rmSync, statSync } from "node:fs";
import { join, dirname, normalize, isAbsolute, relative, extname } from "node:path";
import { createHash } from "node:crypto";
import { readFile, rename, unlink, writeFile } from "node:fs/promises";

const tmp = "build/test-modules-tmp";
rmSync(tmp, { recursive: true, force: true });
console.log("exists before:", existsSync(tmp));
mkdirSync(tmp + "/sub/deep", { recursive: true });
console.log("exists after:", existsSync(tmp));

const file = join(tmp, "sub", "deep", "note.txt");
console.log("join:", file);
writeFileSync(file, "hello mikro");
console.log("read:", readFileSync(file, "utf8"));
console.log("read buffer length:", readFileSync(file).length);
const st = statSync(file);
console.log("stat size:", st.size, "isFile:", st.isFile(), "isDir:", st.isDirectory());

const entries = readdirSync(dirname(file), { withFileTypes: true });
for (const e of entries) console.log("entry:", e.name, e.isFile(), e.isDirectory());

console.log("dirname:", dirname(file));
console.log("normalize:", normalize("a/./b/../c//d"));
console.log("isAbsolute:", isAbsolute("/abs"), isAbsolute("rel"));
console.log("relative:", relative("/a/b/c", "/a/b/d/e"));
console.log("extname:", extname(file), extname("noext"));

console.log("hash:", createHash("sha256").update("mikrojs").digest("hex"));
console.log("hash streamed:", createHash("sha256").update("mik").update("rojs").digest("hex"));

async function checkFsPromises() {
  const p = join(tmp, "sub", "promises.txt");
  await writeFile(p, "async bytes");
  const back = await readFile(p, "utf8");
  console.log("promises read:", back);
  const tmpRename = join(tmp, "sub", "renamed.txt");
  await rename(p, tmpRename);
  console.log("rename ok:", existsSync(tmpRename));
  await unlink(tmpRename);
  console.log("unlink ok:", !existsSync(tmpRename));
}
/* Top-level await : the check runs to completion before the
 * cleanup — the sync-unwrap era let rmSync race a parked body (node
 * FATALs the same way on the raced shape; the pin must not depend on a
 * remainder). */
try {
  await checkFsPromises();
} catch (e) {
  console.log("FATAL:", e && e.message ? e.message : String(e));
}
rmSync(tmp, { recursive: true, force: true });
console.log("after rm:", existsSync(tmp));
