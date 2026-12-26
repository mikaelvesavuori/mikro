/* — the object-chain foundation: the packages' isPlainObject feature-detects broke because
 * plain literals chained to nothing. The canonical chain now closes:
 * every plain literal, every kind prototype, the whole Error family,
 * every class methods table, the generator/WeakRef faces — and
 * instanceof walks it node-true. The carrier's own-name set matches
 * node (the Annex-B quartet and toLocaleString stay out — documented
 * in docs/deviations.md). */

// — the chain closes on the canonical carrier
console.log("plain:", Object.getPrototypeOf({}) === Object.prototype, Object.getPrototypeOf(Object.create(null)) === null);
console.log("ident:", ({}).hasOwnProperty === Object.prototype.hasOwnProperty, ({}).toString === Object.prototype.toString, ({}).valueOf === Object.prototype.valueOf);
// (the reliability sweep): isPrototypeOf joins the carrier copy
console.log("ident2:", ({}).isPrototypeOf === Object.prototype.isPrototypeOf, typeof Object.prototype.isPrototypeOf);
console.log("carrier:", Object.getPrototypeOf(Object.prototype) === null, Object.prototype.constructor === Object);

// — the kind prototypes close on it
console.log("kinds:", Object.getPrototypeOf(Array.prototype) === Object.prototype, Object.getPrototypeOf(Set.prototype) === Object.prototype, Object.getPrototypeOf(Map.prototype) === Object.prototype, Object.getPrototypeOf(Error.prototype) === Object.prototype);

// — classes: the methods table chains (and heritage over it)
class Base { m() { return 7; } }
class Kid extends Base { n() { return 8; } }
console.log("class:", new Kid().m(), new Kid().n(), Object.getPrototypeOf(Base.prototype) === Object.prototype, Object.getPrototypeOf(Kid.prototype) === Base.prototype);

// — instanceof walks the whole chain (the census rows)
console.log("iobj:", [] instanceof Object, new Map() instanceof Object, new Set() instanceof Object, new Error() instanceof Object, new Date() instanceof Object, (function () {}) instanceof Object, new Kid() instanceof Object, new Base() instanceof Object);
console.log("iobj-props:", "s" instanceof Object, 5 instanceof Object, Symbol() instanceof Object, null instanceof Object, undefined instanceof Object);
console.log("ikind:", [] instanceof Array, new Map() instanceof Map, new Set() instanceof Set, new Kid() instanceof Base, new Kid() instanceof Kid, [] instanceof Map, new Map() instanceof Set);

// — enumeration safety: the carrier's plants are non-enumerable, so
// for-in/keys/JSON never see them through the chain
const leakScan = { a: 1 };
let acc = [];
for (const k in leakScan) acc.push(k);
console.log("forin:", acc.join("|"), Object.keys(leakScan).join("|"), Object.keys([]).join("|"), JSON.stringify(leakScan));
let acc2 = [];
for (const k in []) acc2.push(k);
console.log("forin-arr:", acc2.join("|"));

// — the Object() ctor's mint and the destructuring rest close too
const { ...restObj } = { q: 1, w: 2 };
console.log("rest:", JSON.stringify(restObj), Object.getPrototypeOf(restObj) === Object.prototype);
console.log("ctor-mint:", Object.getPrototypeOf(Object()) === Object.prototype);
