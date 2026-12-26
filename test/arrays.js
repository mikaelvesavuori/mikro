// The Array family's spec truths: elisions are real holes (callbacks
// skip them, hasOwn/in answer false, spread reads undefined), fromIndex
// wraps per spec, includes reads holes as undefined (ES2016), the reduce
// family is hole-aware, new Array(n) builds holes, and the whole visit/
// search/slice family accepts generic receivers (arguments objects,
// length-bearing plain objects, strings). The mutating family (sort/
// splice/reverse/fill/copyWithin/flat) stays array-only — loud.
// All node-diffed byte-for-byte.
const cnt = f => { let n = 0; f(() => n++); return n; };
const t = [];
const q = (l, f) => { try { t.push(l + ":" + JSON.stringify(f())); } catch (e) { t.push(l + ":" + (e.name || e.constructor.name)); } };

// elisions
q("eli-len", () => [,,1].length);
q("eli-map-count", () => cnt(cb => [,,1].map(cb)));
q("eli-map", () => JSON.stringify([,,1].map(() => 5)));
q("eli-map-holes", () => { const r = [,,1].map(() => 5); return [r.length, 0 in r, r[1]].join(","); });
q("eli-every", () => [,].every(() => false));
q("eli-some", () => [1,].some(() => false));
q("eli-forEach-count", () => cnt(cb => [,,1].forEach(cb)));
q("eli-filter", () => JSON.stringify([,,1].filter(() => true)));
q("eli-join", () => [,,1].join("-"));
q("eli-json", () => JSON.stringify([,,1]));
q("eli-str", () => "" + [,,1]);
q("eli-spread", () => JSON.stringify([...[,,1]]));
q("eli-read", () => [,,1][0]);
q("eli-hasOwn", () => Object.hasOwn([,,1], 0));
q("eli-in", () => { const a = [,,1]; return 0 in a; });
q("eli-reduce", () => [,,1].reduce((x, y) => x + y));
q("eli-reduceR", () => [,5].reduceRight((a, b) => a + b));
q("delete-hole", () => { const a = [1, 2, 3]; delete a[1]; return [a.length, 1 in a, JSON.stringify(a)].join(","); });
q("delete-map", () => { const a = [1, 2, 3]; delete a[0]; return JSON.stringify(a.map(() => 7)); });
q("pop-hole", () => { const a = [1, ,]; return [a.pop(), a.length].join(","); });

// new Array / Array
q("new-arr3", () => { const a = new Array(3); return [a.length, 0 in a, a[0]].join(","); });
q("new-arr3-map", () => cnt(cb => new Array(3).map(cb)));
q("new-arr-frac", () => new Array(3.5).length);
q("new-arr-neg", () => new Array(-1).length);
q("new-arr-multi", () => JSON.stringify(new Array("a", 3)));
q("call-arr", () => [Array(3).length, JSON.stringify(Array("x"))].join(","));
q("typeof-Array", () => typeof Array);
q("instof", () => [([] instanceof Array), (new Array(2) instanceof Array)].join(","));
q("proto-identity", () => [].toString === Array.prototype.toString);

// fromIndex / search
q("indexOf-from", () => [1,2,3,2].indexOf(2, -3));
q("indexOf-neg", () => [1,2,3,2].indexOf(2, -10));
q("lastIdx-from", () => [1,2,3,2].lastIndexOf(2, 2));
q("lastIdx-neg", () => [1,2,3,2].lastIndexOf(2, -2));
q("indexOf-undef", () => [,undefined].indexOf(undefined));
q("includes-nan", () => [[NaN].includes(NaN), [NaN].indexOf(NaN)].join(","));
q("includes-holes-as-undef", () => [,].includes(undefined));
q("includes-from", () => [[1,2,3].includes(2, -2), [1,2,3].includes(1, 5)].join(","));

// reduce family
q("reduce-empty-noInit", () => [].reduce((x, y) => x + y));
q("reduce-init", () => [1,2,3].reduce((a, b) => a + b, 10));
q("reduce-holes", () => [,,5].reduce((a, b) => a + b, 1));
q("reduceR", () => [1,2,3].reduceRight((a, b) => a + b, 0));

// splice + sort (spec clamps/stability/holes)
q("splice-clamp", () => JSON.stringify([1,2,3,4,5].splice(-3, 2)));
q("splice-insert", () => { const a = [1,2,3,4]; const r = a.splice(1, 1, "x", "y"); return [JSON.stringify(a), JSON.stringify(r)].join("|"); });
q("splice-zero", () => { const a = [1,2,3]; return [JSON.stringify(a.splice(1, 0, 9)), JSON.stringify(a)].join("|"); });
q("splice-oob", () => JSON.stringify([1,2,3].splice(10, 2)));
q("splice-holes", () => { const a = [,,1]; const r = a.splice(0, 2); return [r.length, 0 in r, 1 in r].join(","); });
q("splice-nodc", () => { const a = [1,2,3]; const r = a.splice(1); return [JSON.stringify(a), JSON.stringify(r)].join("|"); });
q("splice-float", () => JSON.stringify([1,2,3,4,5].splice(1.7, 1.2)));
q("sort-stable", () => { const a = []; for (let i = 0; i < 26; i++) a.push({k: String.fromCharCode(97 + (i % 2)), i}); a.sort((x, y) => x.k < y.k ? -1 : x.k > y.k ? 1 : 0); return a.map(o => o.i).join(); });
q("sort-holes", () => { const a = [3,,1,,2]; a.sort(); return [JSON.stringify(a), a.length].join(","); });
q("sort-undef", () => { const a = [3, undefined, 1, undefined, 2]; a.sort(); return [JSON.stringify(a), a.length].join(","); });
q("sort-cmp-holes", () => { const a = [3, undefined, 1,, 2]; a.sort((x, y) => x - y); return JSON.stringify(a); });

// hole-preserving copies
q("slice-holes", () => { const r = [1,,3].slice(0, 2); return [JSON.stringify(r), 1 in r].join(","); });
q("concat-holes", () => { const r = [1,,2].concat([3,,4]); return [JSON.stringify(r), 1 in r, 4 in r].join(","); });
q("fill-holes", () => JSON.stringify([,,1].fill(7)));
q("copyWithin-holes", () => { const a = [,1,,3]; a.copyWithin(0, 1); return [JSON.stringify(a), 0 in a].join(","); });
q("at-hole", () => [,,1].at(0));

// generic receivers (the arguments-object idioms especially)
q("args-slice", () => function () { return Array.prototype.slice.call(arguments).length; }(1, 2, 3));
q("args-join", () => function () { return Array.prototype.join.call(arguments, "-"); }("a", "b", "c"));
q("args-forEach", () => function () { let s = ""; Array.prototype.forEach.call(arguments, x => s += x); return s; }("x", "y"));
q("args-reduce", () => function () { return Array.prototype.reduce.call(arguments, (a, b) => a + b, 0); }(1, 2, 3, 4));
q("args-indexOf", () => function () { return Array.prototype.indexOf.call(arguments, 2); }(1, 2, 3));
q("gen-map", () => Array.prototype.map.call({0: "a", 1: "b", length: 2}, x => x).join());
q("gen-len-getter", () => Array.prototype.map.call({get length() { return 2; }, 0: "x", 1: "y"}, v => v).join());
q("gen-short-len", () => Array.prototype.map.call({0: "a", 1: "b", length: 1}, x => x).join());
q("gen-join-str", () => Array.prototype.join.call("abc", "-"));
q("gen-at-str", () => Array.prototype.at.call("abc", -1));
q("gen-includes-str", () => Array.prototype.includes.call("elf", "l"));
q("gen-msg-str", () => Array.prototype.map.call("elf", s => s.toUpperCase()).join());
q("gen-prim", () => Array.prototype.map.call(42, x => x).length);
q("gen-null", () => Array.prototype.map.call(null, x => x).length);
q("gen-concat", () => Array.prototype.concat.call({0: "a", length: 1}, [1]).length);
q("gen-thisarg", () => Array.prototype.map.call({0: 5, length: 1}, function (v) { return [v, this.k]; }, {k: 9}));

// spread/iteration of holes
q("spread-eli", () => { const a = [...[,,1]]; return [a.length, a[0], 1 in a].join(","); });
q("forof-eli", () => { let s = ""; for (const v of [,,1]) s += v; return s; });

console.log(t.join("\n"));

// loud-only pins (node accepts these; mikro keeps them out of profile or
// array-only — classified in the t262 runner, never
// silent):
// Array.prototype.sort.call({length:1, 0:"x"}) -> TypeError (the
// mutating family — sort/splice/reverse/fill/copyWithin/flat — is
// array-only, loud "on non-array")
// class X extends Array {} -> TypeError "class extends Array is not
// in the Mikro profile" (the species family stays out; the
// Array ctor itself is in — see the new-arr pins above)
