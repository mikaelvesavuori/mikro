// sequential fetches — each one forces the GC-heavy post-handler path
const base = "http://127.0.0.1:29501";
let okCount = 0;
for (let i = 0; i < 30; i++) {
  const r = await fetch(base + "/anchor-" + i);
  const j = await r.json();
  if (j.ok === true) okCount++;
}
console.log("eager-gc: " + okCount + "/30 200s");
