// The RegExp-face tier : @@matchAll, the RegExp String
// Iterator, the user-exec honor (Get(rx, "exec"); a callable exec is
// called and its result interpreted per protocol; otherwise the
// builtin path runs), species handling. Byte-compared against Node.

const r = /a/g;
const it = r[Symbol.matchAll]("aab");
console.log("protoTag:", Object.getPrototypeOf(it)[Symbol.toStringTag]);
console.log("self:", it[Symbol.iterator]() === it);
for (const m of it) console.log("match:", m[0]);
console.log("global match:", JSON.stringify("a1a2a".match(/a/g)));

// flags come from the flags string (the @@matchAll era law): a shadowed
// "g" makes a non-global internal regex global for matchAll
const shadow = /b/;
Object.defineProperty(shadow, "flags", { value: "g" });
console.log("flag shadow:", [...shadow[Symbol.matchAll]("bb")].map(m => m[0]));

// lastIndex is cached at call time and seeded onto the matcher
const li = /c/g; li.lastIndex = 2;
const it2 = li[Symbol.matchAll]("abcabc");
li.lastIndex = 0;
/* cached at call time: iteration starts at 2, so two matches; without
 * the cache it would find three */
console.log("li cached:", [...it2].length);

// species constructor is honored (called with (regexp, flags))
class Sub extends RegExp {
  static get [Symbol.species]() {
    return class extends RegExp {
      constructor(src, flags) { console.log("species ctor:", arguments.length); super(src, flags); }
    };
  }
}
const sr = new Sub("d", "g");
console.log("species out:", [...sr[Symbol.matchAll]("dd")].map(m => m[0]));

// species undefined falls back to %RegExp%
const uf = /e/g; uf.constructor = undefined;
console.log("species undefined:", [...uf[Symbol.matchAll]("e1e")].map(m => m[0]));

// String.prototype.matchAll through the symbol path
console.log("string matchAll:", [..."axbx".matchAll(/x/g)].map(m => m[0]));

// the user-exec honor: @@replace calls a replacement exec and reads
// .index/.length off its result object (units)
const r2 = /b+/g;
let calls = 0;
r2.exec = function() {
  calls++;
  if (calls === 1) return { 0: "bb", index: 0, length: 1 };
  return null;
};
console.log("honor replace:", "abb".replace(r2, "X"), "calls:", calls);

// a custom exec's result index drives the fn replacer's offset
const r3 = /[a-z]+/g;
r3.exec = function(s) {
  if (!this.done) { this.done = true; return { 0: "abc", index: 1, length: 1 }; }
  return null;
};
console.log("honor offset:", "xabc".replace(r3, (m, p) => "[" + p + "]"));

// the empty-match advance: matchAll over an empty-matching global regex
// advances one code point per step under u
const eu = /(?:)/gu;
console.log("empty advance astral:", [..."𝌆x𝌆".matchAll(eu)].length);
console.log("empty advance ascii:", [..."ab".matchAll(eu)].length);

// a result with a "0" getter that throws mid-walk propagates (@@replace)
const r4 = /y/g;
r4.exec = function() {
  return { get 0() { throw new Error("zero-trap"); } };
};
try { "yyy".replace(r4, "x"); console.log("zero-trap: no throw"); }
catch (e) { console.log("zero-trap:", e.message); }

// read-only lastIndex after a trap: @@match throws
const r5 = /b/g;
Object.defineProperty(r5, "exec", {
  get() { Object.defineProperty(r5, "lastIndex", { writable: false }); }
});
try { r5[Symbol.match]("abc"); console.log("li-trap: no throw"); }
catch (e) { console.log("li-trap:", e.constructor.name); }

// tail: the accessor-face laws + the ctor identity clause
const face = /a(b)?/gi;
console.log("own keys:", Object.getOwnPropertyNames(face).join("|"));
console.log("tag:", Object.prototype.toString.call(face));
console.log("proto global:", Object.getPrototypeOf(face).global);
console.log("proto flags:", JSON.stringify(Object.getPrototypeOf(face).flags));
console.log("proto source:", Object.getPrototypeOf(face).source);
console.log("proto hasIndices:", Object.getPrototypeOf(face).hasIndices);
console.log("shadow-d:", (() => { const x = /a/gi; Object.defineProperty(x, "hasIndices", { value: true }); return x.flags; })());
console.log("shadow-v:", (() => { const x = /a/gi; Object.defineProperty(x, "unicodeSets", { value: true }); return x.flags; })());
const ro = /c/g;
Object.defineProperty(ro, "global", { value: true });
console.log("shadow-true:", ro.flags);
try { Object.getOwnPropertyDescriptor(RegExp.prototype, "global").get.call(5); } catch (e) { console.log("prim-global:", e.message); }
try { Object.getOwnPropertyDescriptor(RegExp.prototype, "flags").get.call("s"); } catch (e) { console.log("prim-flags:", e.message); }
try { Object.getOwnPropertyDescriptor(RegExp.prototype, "source").get.call({}); } catch (e) { console.log("plain-source:", e.message); }
console.log("plain-flags:", JSON.stringify(Object.getOwnPropertyDescriptor(RegExp.prototype, "flags").get.call({})));
console.log("identity:", RegExp(face) === face);
console.log("identity-flags-undef:", RegExp(face, undefined) === face);
console.log("identity-void0:", RegExp(face, void 0) === face);
console.log("identity-iife:", RegExp(/q/, (function () { return undefined; })()) === undefined);
console.log("new:", new RegExp(face) === face);
console.log("explicit-flags:", RegExp(face, "g") === face);
const fake = { constructor: RegExp, [Symbol.match]: true };
console.log("match-fake:", RegExp(fake) === fake);
const fake2 = { [Symbol.match]: true, constructor: class extends RegExp {} };
console.log("fake-minted:", JSON.stringify(RegExp(fake2).source), JSON.stringify(RegExp(fake2).flags));
try { new RegExp("x{1}{1,}"); console.log("q-after-q: NO THROW"); } catch (e) { console.log("q-after-q:", e.constructor.name); }
try { new RegExp("{1,}x"); console.log("leading-q: NO THROW"); } catch (e) { console.log("leading-q:", e.constructor.name); }
console.log("literal-brace:", new RegExp("x{").source, new RegExp("a{,2}").source, new RegExp("{,}").source);
