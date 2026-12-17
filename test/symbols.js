// — Symbol: the unique-identity primitive (value tier) —
const s1 = Symbol("desc1");
const s2 = Symbol("desc1");
console.log("typeof:", typeof s1);
console.log("uniqueness:", s1 === s2, s1 === s1);
console.log("desc:", s1.description, Symbol().description);
console.log("toString:", s1.toString(), Symbol().toString());
console.log("explicit String:", String(s1));
console.log("valueOf:", s1.valueOf() === s1);
const r1 = Symbol.for("reg");
const r2 = Symbol.for("reg");
console.log("registry:", r1 === r2, r1.description);
console.log("keyFor:", Symbol.keyFor(r1), Symbol.keyFor(s1));
console.log("wellknown:", typeof Symbol.iterator,
    Symbol.iterator.description,
    Symbol.iterator === Symbol.iterator,
    Symbol.iterator !== Symbol.hasInstance);
console.log("proto:", typeof Symbol.prototype,
    Symbol.prototype.constructor === Symbol,
    Symbol.prototype.toString.call(Symbol("p")));
try { new Symbol("x"); } catch (e) { console.log("new throws:", e.constructor.name); }
try { "x" + s1; } catch (e) { console.log("poison-str:", e.constructor.name); }
try { 1 + s1; } catch (e) { console.log("poison-num:", e.constructor.name); }
try { `${s1}`; } catch (e) { console.log("tpl:", e.constructor.name); }
console.log("keys:", Object.getOwnPropertySymbols({ a: 1 }).length);
var o9 = { a: 1 };
// — the identity-keyed property tier —
o9[s1] = "val";                     // own data prop under identity
console.log("sym-key write:", o9[s1]);
console.log("sym-key identity:", o9[Symbol("desc1")] === undefined);
console.log("sym-key keys-skip:", Object.keys(o9).join(","), Object.values(o9).length);
console.log("sym-key gops:", Object.getOwnPropertySymbols(o9).length === 1);
console.log("sym-key gops-eq:", Object.getOwnPropertySymbols(o9)[0] === s1);
console.log("sym-key gopd:", Object.getOwnPropertyDescriptor(o9, s1).value);
console.log("sym-key hasOwn:", Object.prototype.hasOwnProperty.call(o9, s1));
console.log("sym-key in:", s1 in o9, Symbol("desc1") in o9);
console.log("sym-key assign:", Object.getOwnPropertySymbols(Object.assign({}, o9)).length);
console.log("sym-key spread:", Object.getOwnPropertySymbols({...o9}).length);
console.log("sym-key json:", JSON.stringify(o9));
console.log("sym-key frozen:", (() => { try { Object.freeze({})[s1] = 1; return "threw"; } catch (e) { return e.message; } })());
console.log("sym-key undef:", (() => { try { undefined[s1]; return "threw"; } catch (e) { return e.message; } })());
console.log("sym-key delete:", delete o9[s1], o9[s1]);
delete o9[s1];
console.log("done");
