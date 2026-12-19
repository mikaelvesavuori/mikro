/* boot-intrinsic GC roots — the iterator family prototypes (%Array/%Set/%Map/%String Iterator),
 * the shared %IteratorPrototype% bases and the lazily-minted module/fetch/timer/ws family protos
 * are GC slab singletons held in static C variables; when a collection recycled their slab as
 * fully-dead, every iterator prologue/step after that walked re-zeroed memory ("Iterator next
is not a function" and silent SIGSEGV deaths). This test allocates in waves across timer yields,
 * forcing collections after each batch boundary, then mints and steps every iterator family.
 * Historically fatal: the unguarded shape died at `Array.from(map.values())` after the first
 * yield-triggered collection. Deterministic output; Node byte-diffed. */
const map = new Map();
for (let i = 0; i < 400; i++) map.set("k" + i, { v: "value-" + i, pad: "z".repeat(24) });
const set = new Set(["alpha", "beta", "gamma"]);
const text = "matching-needle-and-haystack";

async function main() {
  for (let wave = 0; wave < 30; wave++) {
    const junk = [];
    for (let i = 0; i < 20000; i++) {
      junk.push({ k: "key-" + i, v: "value-" + wave + "-" + i, nested: { a: [1, 2, 3, i], b: "y".repeat(20) } });
    }
    let sink = 0;
    for (const item of junk) sink += item.k.length;
    if (wave % 5 === 0) await new Promise((resolve) => setTimeout(resolve, 0));
  }
  let sink = 0;
  const names = Array.from(map.values()).map((fn) => fn.v);
  for (const v of map.values()) sink += v.v.length;
  for (const [k, v] of map) sink += k.length + v.pad.length;
  for (const s of set) sink += s.length;
  for (const ch of text) sink += ch.length;
  const arr = [...map.keys()].length + [...set].length + [...map.values()].length;
  let spread = 0;
  for (const s of set.values()) spread += s.v ? s.v.length : s.length;
  console.log("names", names.length, "sink", sink, "arr", arr, "spread", spread);
}
main();
