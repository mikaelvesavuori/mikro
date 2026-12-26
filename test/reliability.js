/* — the reliability rows: the ES2023 copy-method quartet, the
 * findLast pair (and the hole-visit law the whole find family carries),
 * the sort comparator guard, Object.getOwnPropertyDescriptors, the
 * groupBy pair, Promise.withResolvers, and the isPrototypeOf chain
 * walk — each pinned byte-true against the Node 26 oracle. */
const t = (f) => { try { return f(); } catch (e) { return "THROW:" + e.name + ":" + e.message; } };
const q = (label, v) => console.log(label + ": " + v);

// — the copy-method quartet (holes read as present undefined; the
// receiver is never touched)
q("with", [1, 2, 3].with(1, 9).join(), [1, 2, 3].with(-1, 9).join(), t(() => [1, 2, 3].with(5, 9)), t(() => [1, 2, 3].with(-5, 9)), JSON.stringify([1, , 3].with(0, 9)));
q("with-frac", [1, 2, 3].with(2.7, 9).join());
q("toReversed", [1, 2, 3].toReversed().join(), JSON.stringify([1, , 3].toReversed()), (() => { const a = [1, 2]; a.toReversed(); return a.join(); })());
q("toSorted", [3, 1, 2].toSorted().join(), [3, 1, 2].toSorted((x, y) => y - x).join(), JSON.stringify([3, 1, , 2].toSorted()), t(() => [3, 1].toSorted(5)));
q("sort-guard", t(() => [3, 1].sort(5).join()), t(() => [3, 1].sort("bad").join()), [3, 1].sort().join());
q("toSpliced", [1, 2, 3, 4].toSpliced(1, 2).join(), [1, 2, 3].toSpliced(1, 0, 9, 8).join(), [1, 2, 3].toSpliced(-2, 1).join(), [1, 2, 3].toSpliced(1).join(), [1, 2, 3].toSpliced().join(), JSON.stringify([1, , 3].toSpliced(0, 1)));
{
  const src = [3, 1];
  const copy = src.toSorted();
  copy.push(4);
  q("copy-fresh", src.join(), copy.join());
}

// — the findLast pair + the find family's hole law (V8 runs the
// predicate for every index, holes as undefined)
q("findLast", [1, 2, 3, 2].findLast((x) => x === 2), [1, 2, 3].findLast((x) => x === 9) ?? "none");
q("findLast-holes", (() => { let n = 0; const v = [, 1, , 2].findLast(() => { n++; return n === 2; }); return n + " " + v; })());
q("find-holes", (() => { let n = 0; [, 1, , 2].find(() => { n++; return false; }); return n; })());
q("findIndex-holes", (() => { let n = 0; const i = [, 1, , 2].findIndex(() => { n++; return n === 3; }); return i; })());
q("findLastIndex", [5, 6, 7].findLastIndex((x) => x % 2 === 1), [2, 4].findLastIndex(() => true) === -1 ? "none" : "?");
q("findLast-cb-err", t(() => [1].findLast(5)));
q("findLast-args", [1, 2].findLast(function (x) { return this.k === x; }, { k: 2 }));
{
  const tail = { length: 2, 0: "a", 1: "b" };
  q("findLast-generic", Array.prototype.findLast.call(tail, (v) => v === "b"));
  q("with-generic", Array.prototype.with.call({ length: 2, 0: "a", 1: "b" }, 0, "z").join());
  q("toRev-generic", Array.prototype.toReversed.call(tail).join());
  q("toSort-generic", Array.prototype.toSorted.call({ length: 2, 0: "b", 1: "a" }).join());
  q("toSpl-generic", Array.prototype.toSpliced.call({ length: 3, 0: "a", 1: "b", 2: "c" }, 1, 1).join());
}

// — Object.getOwnPropertyDescriptors (the singular gOPD's records, per
// own name incl. symbols; insertion order)
q("gopds-data", JSON.stringify(Object.getOwnPropertyDescriptors({ a: 1 })));
q("gopds-accessor", JSON.stringify(Object.getOwnPropertyDescriptors({ get a() { return 1; } })));
q("gopds-arr", JSON.stringify(Object.getOwnPropertyDescriptors([1])));
q("gopds-order", (() => { const o = {}; o.z = 1; o.a = 2; return Object.keys(Object.getOwnPropertyDescriptors(o)).join("|"); })());
q("gopds-sym", (() => { const k = Symbol("s"); const o = {}; o[k] = 1; return Object.getOwnPropertyDescriptors(o)[k] !== undefined ? "sym" : "?"; })());

// — the groupBy pair (Object: null-prototype + ToPropertyKey + first-
// appearance order; Map: raw keys, no coercion)
q("gb-obj", JSON.stringify(Object.groupBy([1, 2, 3, 4], (x) => (x % 2 === 0 ? "even" : "odd"))));
q("gb-order", JSON.stringify(Object.groupBy(["a", "bb", "c", "dd"], (x) => x.length)));
q("gb-nullproto", Object.getPrototypeOf(Object.groupBy([], () => "k")) === null ? "null-proto" : "?");
q("gb-numkey", JSON.stringify(Object.groupBy([9], (x) => x)));
q("gb-holes", JSON.stringify(Object.groupBy([, 1], (x) => (x === undefined ? "u" : "n"))));
q("gb-cb-err", t(() => Object.groupBy([], 5)));
q("gb-map", (() => { const m = Map.groupBy([1, 2, 3], (x) => x % 2); return [...m.keys()].join("|") + " " + m.get(1).join() + " " + m.get(0).join(); })());
q("gb-map-raw", (() => { const k = { id: 1 }; const m = Map.groupBy([[k, 1]], (e) => e[0]); return [...m.keys()][0] === k ? "identity" : "?"; })());

// — Promise.withResolvers (the ctor's own bound pair)
q("wr-resolve", (() => { const { promise, resolve, reject } = Promise.withResolvers(); resolve(7); return typeof promise + " " + typeof resolve + " " + typeof reject; })());
q("wr-settle", (async () => { const { promise, resolve } = Promise.withResolvers(); resolve(41); const v = await promise; const { promise: p2, reject: r2 } = Promise.withResolvers(); r2(new Error("no")); const r = await p2.then(() => "ok", (e) => "rej:" + e.message); return v + " " + r; })());

// — isPrototypeOf (the chain membership walk; null/undefined V is a
// quiet false — probed; primitive V stays false, out-of-profile with the
// no-boxing tier for the boxed rows nobody prints)
q("ipo", Object.prototype.isPrototypeOf([]), Array.prototype.isPrototypeOf([]), Object.getPrototypeOf({}).isPrototypeOf(Array.prototype), ({}).isPrototypeOf(Object.prototype));
q("ipo-nested", (() => { const base = {}; const derived = Object.create(base); return base.isPrototypeOf(derived) + " " + Object.prototype.isPrototypeOf(derived); })());
q("ipo-regions", (() => { class A {} const a = new A(); return A.prototype.isPrototypeOf(a) + " " + Object.prototype.isPrototypeOf(a); })());
q("ipo-quiet", ({}).isPrototypeOf(null), ({}).isPrototypeOf(undefined), [].constructor.prototype.isPrototypeOf([]));
q("ipo-prim", ({}).isPrototypeOf("s"), ({}).isPrototypeOf(5), ({}).isPrototypeOf({}));
