// The native function face law — pinned byte-true against the
// Node 26 oracle. Every resident carries own name + length with
// {w:false, e:false, c:true}; constructors carry own prototype with
// {w:false, e:false, c:false}; delete of a built-in's length works
// (configurable); the spec strict-write TypeError follows from
// non-writability; function-constructor instances keep their own.

const d = (o, k) => {
  const x = Object.getOwnPropertyDescriptor(o, k);
  return x ? ("value" in x ? "v" : "a") + " w" + (x.writable ? "1" : "0") +
             " e" + (x.enumerable ? "1" : "0") + " c" + (x.configurable ? "1" : "0")
           : "none";
};

// — constructors: own prototype {w:0,e:0,c:0}, own name/length {w:0,e:0,c:1}
for (const [label, fn] of [
  ["Boolean", Boolean], ["Number", Number], ["String", String],
  ["Array", Array], ["Object", Object], ["Date", Date],
  ["Symbol", Symbol], ["Set", Set], ["Map", Map],
  ["WeakMap", WeakMap], ["WeakSet", WeakSet], ["Promise", Promise],
  ["RegExp", RegExp], ["ArrayBuffer", ArrayBuffer], ["DataView", DataView],
  ["Uint8Array", Uint8Array], ["Int8Array", Int8Array], ["Float64Array", Float64Array],
  ["URL", URL], ["URLSearchParams", URLSearchParams],
  ["Iterator", Iterator], ["DOMException", DOMException],
  ["TextEncoder", TextEncoder], ["TextDecoder", TextDecoder],
]) {
  console.log(label, "len:", d(fn, "length"), "name:", d(fn, "name"),
              "proto:", d(fn, "prototype"));
}

// — non-constructor natives: own name/length, no own prototype
console.log("Math.max proto:", d(Math.max, "prototype"));
console.log("Math.max len:", d(Math.max, "length"), "hypot:", Math.hypot.length, "abs:", Math.abs.length);
console.log("Math.min len:", Math.min.length, "atan2:", Math.atan2.length);
console.log("JSON.parse:", JSON.parse.length, "stringify:", JSON.stringify.length);
console.log("Object.keys:", Object.keys.length, "defineProperty:", Object.defineProperty.length,
            "fromEntries:", Object.fromEntries.length, "is:", Object.is.length);
console.log("Object.getOwnPropertyNames:", Object.getOwnPropertyNames.length,
            "assign:", Object.assign.length, "create:", Object.create.length);
console.log("Object.getPrototypeOf:", Object.getPrototypeOf.length,
            "setPrototypeOf:", Object.setPrototypeOf.length,
            "hasOwn:", Object.hasOwn.length);
console.log("String.fromCharCode:", String.fromCharCode.length,
            "fromCodePoint:", String.fromCodePoint.length,
            "raw:", String.raw.length);
console.log("Array.from:", Array.from.length, "of:", Array.of.length,
            "isArray:", Array.isArray.length, "fromAsync:", Array.fromAsync.length);
console.log("Array.prototype.map:", Array.prototype.map.length,
            "reduce:", Array.prototype.reduce.length,
            "concat:", Array.prototype.concat.length,
            "splice:", Array.prototype.splice.length);
console.log("String.prototype.charAt:", String.prototype.charAt.length,
            "split:", String.prototype.split.length,
            "substring:", String.prototype.substring.length);
console.log("decodeURI:", decodeURI.length, "encodeURIComponent:", encodeURIComponent.length,
            "parseInt:", parseInt.length, "parseFloat:", parseFloat.length,
            "isNaN:", isNaN.length, "isFinite:", isFinite.length);
console.log("Promise.resolve:", Promise.resolve.length,
            "all:", Promise.all.length, "allSettled:", Promise.allSettled.length,
            "any:", Promise.any.length, "race:", Promise.race.length);
console.log("Date.UTC:", Date.UTC.length, "now:", Date.now.length,
            "parse:", Date.parse.length, "setTime:", Date.prototype.setTime.length);
console.log("RegExp.prototype.test:", RegExp.prototype.test.length,
            "exec:", RegExp.prototype.exec.length);
console.log("RegExp.escape:", RegExp.escape && RegExp.escape.length);
console.log("Uint8Array.from:", Uint8Array.from.length, "of:", Uint8Array.of.length);
console.log("Iterator.from:", Iterator.from.length, "concat:", Iterator.concat.length);
console.log("Iterator.prototype.map:", Iterator.prototype.map.length,
            "filter:", Iterator.prototype.filter.length,
            "take:", Iterator.prototype.take.length,
            "drop:", Iterator.prototype.drop.length,
            "flatMap:", Iterator.prototype.flatMap.length,
            "reduce:", Iterator.prototype.reduce.length,
            "toArray:", Iterator.prototype.toArray.length,
            "forEach:", Iterator.prototype.forEach.length,
            "some:", Iterator.prototype.some.length,
            "every:", Iterator.prototype.every.length,
            "find:", Iterator.prototype.find.length);

// — generator fns: next/return/throw take one argument
function* g() {}
const gi = Object.getPrototypeOf(g());
console.log("gen next:", gi.next.length, "return:", gi.return.length,
            "throw:", gi.throw.length);

// — iterator instance: next is 0
console.log("arr iter next:", Object.getPrototypeOf([][Symbol.iterator]()).next.length);

// — bound functions: max(0, target.length - boundArgs)
console.log("parseInt.bind(null).length:", parseInt.bind(null).length);
console.log("parseInt.bind(null, 2).length:", parseInt.bind(null, 2).length);

// — delete: length is configurable (delete must succeed)
console.log("delete Math.max.length:", delete Math.max.length,
            "gone:", Math.max.hasOwnProperty("length"));
console.log("delete String.prototype.charAt.length:", delete String.prototype.charAt.length);

// — non-enumerability: for-in over a native shows nothing
console.log("for-in Boolean keys:", JSON.stringify(Object.keys(Boolean)));
console.log("for-in Math.max keys:", JSON.stringify(Object.keys(Math.max)));

// — strict write to a non-writable built-in name/length throws TypeError
"use strict";
{
  try { Object.defineProperty(Boolean, "prototype", {value: 1}); console.log("proto redeclare: NOTHROW"); }
  catch (e) { console.log("proto redeclare:", e.constructor.name); }
}

// — gOPD / hasOwnProperty / propertyIsEnumerable agree with own props
console.log("gOPD own Math.max:", JSON.stringify(Object.getOwnPropertyDescriptor(Math.max, "length")));
console.log("hasOwn name:", Math.max.hasOwnProperty("name"), "gOPD name:",
            JSON.stringify(Object.getOwnPropertyDescriptor(Math.max, "name")));

// — name for @@-keyed natives is the spec's [Symbol.x] form
console.log("regex matchall name:", RegExp.prototype[Symbol.matchAll].name,
            "length:", RegExp.prototype[Symbol.matchAll].length);
console.log("regex match name:", RegExp.prototype[Symbol.match].name);
