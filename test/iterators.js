/* the for-of iterator protocol — custom
 * iterables drive next()/result objects through the loop, the four
 * containers' intrinsic Symbol.iterator works, break closes via
 * return() and normal completion never does, and the refusals are
 * node's exact texts. Byte-diffed against the Node 26 oracle. */

// the result-object face: enumerable value/done in insertion order
const arrIter = [10, 20][Symbol.iterator]();
const r1 = arrIter.next();
console.log("res:", JSON.stringify(r1), Object.keys(r1).join("|"),
            Object.getOwnPropertyDescriptor(r1, "value").enumerable,
            Object.getOwnPropertyDescriptor(r1, "done").enumerable);
console.log("drain:", JSON.stringify(arrIter.next()), JSON.stringify(arrIter.next()));

// Set/Map/String intrinsics
const setIter = new Set(["a", "b"])[Symbol.iterator]();
console.log("set-it:", JSON.stringify(setIter.next()), JSON.stringify(setIter.next()));
const mapIter = new Map([[1, "x"], [2, "y"]])[Symbol.iterator]();
console.log("map-it:", JSON.stringify(mapIter.next().value), Array.isArray(mapIter.next().value));
const strIter = "hé "[Symbol.iterator]();
console.log("str-it:", strIter.next().value.length, strIter.next().value, JSON.stringify(strIter.next()));

// a custom iterable through for-of (the silent-zero-iterations misparse is dead)
const myIter = {};
myIter[Symbol.iterator] = function () {
  let i = 0;
  return { next() { return i < 3 ? { value: i++, done: false } : { value: undefined, done: true }; } };
};
const seen = [];
for (const v of myIter) seen.push(v);
console.log("custom-forof:", seen.join(","));

// the method is fetched fresh per loop entry (two loops = two calls)
let calls = 0;
const single = {
  [Symbol.iterator]() { calls++; return { next: () => ({ done: true }) }; }
};
for (const v of single) {}
for (const v of single) {}
console.log("iter-calls:", calls);

// done-true with a value: for-of never yields it
const valOnEnd = {};
valOnEnd[Symbol.iterator] = function () {
  let i = 0;
  return { next: () => i < 2 ? { value: i++, done: false } : { value: 99, done: true } };
};
const seenEnd = [];
for (const v of valOnEnd) seenEnd.push(v);
console.log("done-value:", seenEnd.join(","));

// break closes via return(); completion never calls it
let closes = 0;
const withReturn = {};
withReturn[Symbol.iterator] = function () {
  let i = 0;
  return { next: () => i < 5 ? { value: i++, done: false } : { done: true },
           return() { closes++; return { value: "closed", done: true }; } };
};
for (const v of withReturn) { if (v === 1) break; }
console.log("break-closes:", closes);
const iter2 = {};
iter2[Symbol.iterator] = function () {
  let i = 0;
  return { next: () => i++ < 2 ? { value: i, done: false } : { done: true },
           return() { closes += 10; return { done: true }; } };
};
for (const v of iter2) {}
console.log("normal-closes:", closes);

// refusals: node's exact texts
try { for (const x of {}) {} } catch (e) { console.log("of-{}:", e.constructor.name, "|", e.message); }
try { for (const x of 5) {} } catch (e) { console.log("of-5:", e.message); }
try { for (const x of null) {} } catch (e) { console.log("of-null:", e.message); }
try { for (const x of undefined) {} } catch (e) { console.log("of-undef:", e.message); }
const badRes = {};
badRes[Symbol.iterator] = function () { return { next: () => 5 }; };
try { for (const x of badRes) {} } catch (e) { console.log("badres:", e.message); }

// the fast containers stay byte-true
let acc = [];
for (const x of [1, , 3]) acc.push(x === undefined ? "_" : x);
console.log("arr:", acc.join(","));
acc = [];
for (const x of new Set([9, 1])) acc.push(x);
console.log("set:", acc.join(","));
acc = [];
for (const x of new Map([["k", "v"]])) acc.push(Array.isArray(x) ? "arr" : "?");
console.log("map:", acc.join(","));
acc = [];
for (const ch of "aé") acc.push(ch.length);
console.log("str:", acc.join(","));

// : spread, Array.from, the container ctors and the combinators
// all drive the protocol (generated from node, byte-identical)
const it3b = { [Symbol.iterator]() { let i = 0; return { next: () => i < 3 ? { value: i++, done: false } : { done: true } }; } };
console.log("lit:", [...it3b], Math.max(...it3b, 10));
console.log("from-iter:", Array.from(it3b).join(","));
console.log("from-obj:", JSON.stringify(Array.from({})),
            JSON.stringify(Array.from({ length: 2, 0: "a", 1: "b" })),
            JSON.stringify(Array.from(5)), JSON.stringify(Array.from(true)));
console.log("from-mapfn:", Array.from(it3b, (x) => x * 10).join(","),
            Array.from("ab", (c, i) => c + i).join(","));
console.log("set-ctor-iter:", [...new Set(it3b)].join(","));
const pairIter2 = { [Symbol.iterator]() { let i = 0; return { next: () => i < 2 ? { value: [String.fromCharCode(107 + i), i++], done: false } : { done: true } }; } };
const mp3 = new Map(pairIter2);
console.log("map-ctor-iter:", mp3.get("k"), mp3.get("l"), mp3.size);
try { new Set(5); } catch (e) { console.log("set-5:", e.message); }
await Promise.all(it3b).then(v => console.log("all-iter:", v.join(",")));
await Promise.race(it3b).then(v => console.log("race-iter:", v));
await Promise.allSettled(it3b).then(v => console.log("settled-iter:", v.length));
Promise.all(5).catch(e => console.log("all-5:", e.message));
Promise.all({}).catch(e => console.log("all-{}:", e.message));
Promise.all(null).catch(e => console.log("all-null:", e.message));
const throwIter2 = { [Symbol.iterator]() { return { next() { throw new Error("boom-next"); } }; } };
Promise.all(throwIter2).catch(e => console.log("all-thrownext:", e.message));
await null;
