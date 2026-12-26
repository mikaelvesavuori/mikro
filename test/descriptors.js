// The descriptor tier : real per-property attributes —
// writable/enumerable/configurable bits, spec defineProperty, gOPD
// carrying the true shapes, amendment rules and V8's exact messages,
// enumeration honored everywhere, Object.create(proto, d),
// defineProperties, and the array length/index descriptor truths.
// All node-diffed byte-for-byte.

const t = [];
const q = (l, f) => { try { t.push(l + ":" + JSON.stringify(f())); } catch (e) { t.push(l + ":" + (e.name || e.constructor.name) + ": " + e.message); } };

// gOPD shapes: literals W|E|C, defineProperty defaults all-false
q("lit-desc", () => { const d = Object.getOwnPropertyDescriptor({ x: 1 }, "x"); return [d.value, d.writable, d.enumerable, d.configurable]; });
q("def-desc", () => { const o = {}; Object.defineProperty(o, "x", { value: 1 }); const d = Object.getOwnPropertyDescriptor(o, "x"); return [d.value, d.writable, d.enumerable, d.configurable]; });
q("def-ret", () => { const o = {}; return Object.defineProperty(o, "x", { value: 1 }) === o; });
q("acc-desc", () => { const o = {}; Object.defineProperty(o, "g", { get() { return 5; } }); const d = Object.getOwnPropertyDescriptor(o, "g"); return [d.enumerable, d.configurable, d.get()]; });
q("arr-len-desc", () => { const d = Object.getOwnPropertyDescriptor([], "length"); return [d.writable, d.enumerable, d.configurable]; });
q("arr-idx-desc", () => { const c = [1, 2, 3]; Object.defineProperty(c, "1", { value: 9, writable: false, enumerable: true, configurable: false }); return JSON.stringify(Object.getOwnPropertyDescriptor(c, "1")); });
q("gopd-missing", () => Object.getOwnPropertyDescriptor({}, "x"));

// writes + deletes
q("write-ro", () => { const o = {}; Object.defineProperty(o, "x", { value: 1 }); o.x = 5; return o.x; });
q("write-ro-msg", () => { const o = {}; Object.defineProperty(o, "x", { value: 1 }); try { o.x = 5; } catch (e) { return e.message; } });
q("del-noncfg", () => { const o = {}; Object.defineProperty(o, "x", { value: 1 }); delete o.x; return "x" in o; });
q("del-msg", () => { const o = {}; Object.defineProperty(o, "x", { value: 1 }); try { delete o.x; } catch (e) { return e.message; } });
q("del-cfg", () => { const o = {}; Object.defineProperty(o, "x", { value: 1, configurable: true }); return delete o.x; });
q("proto-write-blocked", () => { const p = {}; Object.defineProperty(p, "x", { value: 1 }); const o = Object.create(p); o.x = 9; return o.x; });
q("ro-write-keeps-enumerable", () => { const o = {}; Object.defineProperty(o, "x", { value: 1, enumerable: true, writable: true, configurable: true }); Object.defineProperty(o, "x", { writable: false }); o.x = 7; return o.x; });
q("write-after-w-false", () => { const o = {}; Object.defineProperty(o, "x", { value: 1, writable: true, configurable: false }); Object.defineProperty(o, "x", { writable: false }); o.x = 9; return o.x; });
q("normal-write-keeps-attrs", () => { const o = {}; Object.defineProperty(o, "x", { value: 1, enumerable: false, writable: true, configurable: true }); o.x = 2; const d = Object.getOwnPropertyDescriptor(o, "x"); return [d.value, d.enumerable, d.writable, d.configurable]; });

// amendment rules + V8's messages
q("amend-value-noncfg", () => { const o = {}; Object.defineProperty(o, "x", { value: 1 }); Object.defineProperty(o, "x", { value: 2 }); return o.x; });
q("redefine-msg", () => { const o = {}; Object.defineProperty(o, "x", { value: 1 }); try { Object.defineProperty(o, "x", { value: 2 }); } catch (e) { return e.message; } });
q("amend-w-false-noncfg", () => { const o = {}; Object.defineProperty(o, "x", { value: 1, writable: false, configurable: false }); Object.defineProperty(o, "x", { writable: false }); return "ok"; });
q("amend-w-true-noncfg", () => { const o = {}; Object.defineProperty(o, "x", { value: 1, writable: false, configurable: false }); Object.defineProperty(o, "x", { writable: true }); return "ok"; });
q("amend-e-noncfg", () => { const o = {}; Object.defineProperty(o, "x", { value: 1 }); Object.defineProperty(o, "x", { enumerable: true }); return "ok"; });
q("cfg-toggles", () => { const o = {}; Object.defineProperty(o, "x", { value: 1, configurable: true }); Object.defineProperty(o, "x", { enumerable: true }); Object.defineProperty(o, "x", { value: 5 }); return [o.x, Object.getOwnPropertyDescriptor(o, "x").enumerable]; });
q("acc-todata", () => { const o = {}; Object.defineProperty(o, "x", { get() { return 1; }, configurable: true }); Object.defineProperty(o, "x", { value: 5, writable: true, enumerable: true, configurable: true }); return o.x; });
q("acc-swap-samefn-ok", () => { const o = {}; const g = function () { return 1; }; Object.defineProperty(o, "x", { get: g, configurable: false }); Object.defineProperty(o, "x", { get: g }); return o.x; });
q("mix-throw-msg", () => { try { Object.defineProperty({}, "x", { value: 1, get() { return 2; } }); } catch (e) { return e.message; } });
q("nonext-new", () => { const o = {}; Object.preventExtensions(o); try { Object.defineProperty(o, "x", { value: 1 }); } catch (e) { return e.message; } });
q("nonext-amend", () => { const o = { x: 1 }; Object.preventExtensions(o); Object.defineProperty(o, "x", { value: 2 }); return o.x; });
q("branding", () => { const o = {}; Object.defineProperty(o, "ro", { get: function () { return 9; } }); return Object.getOwnPropertyDescriptor(o, "ro").get.name; });

// enumeration
q("enum-keys", () => { const o = { a: 1 }; Object.defineProperty(o, "b", { value: 2, enumerable: true, writable: true, configurable: true }); Object.defineProperty(o, "h", { value: 3 }); return Object.keys(o); });
q("enum-assign", () => { const s = { a: 1 }; Object.defineProperty(s, "b", { value: 2 }); return Object.keys(Object.assign({}, s)); });
q("enum-forin", () => { const o = { a: 1 }; Object.defineProperty(o, "b", { value: 2 }); let s = ""; for (const k in o) s += k; return s; });
q("enum-gopn", () => { const o = { a: 1 }; Object.defineProperty(o, "b", { value: 2 }); return Object.getOwnPropertyNames(o); });
q("pie", () => { const o = Object.defineProperty({ a: 1 }, "y", { value: 2 }); return [o.propertyIsEnumerable("a"), o.propertyIsEnumerable("y"), o.propertyIsEnumerable("z")]; });

// Object.create(proto, d) + defineProperties
q("create-d", () => { const p = { m() { return 1; } }; const o = Object.create(p, { x: { value: 42, enumerable: true } }); return [o.x, o.m(), Object.keys(o)]; });
q("create-null-map", () => { const o = Object.create(null, { x: { value: 3 } }); return [o.x, Object.getPrototypeOf(o)]; });
q("defprops", () => { const o = Object.defineProperties({}, { a: { value: 1, enumerable: true, writable: true, configurable: true } }); return [o.a, Object.keys(o)]; });

// the array length/index descriptor truths (strict)
q("arr-len-trunc", () => { const a = [1, 2, 3]; Object.defineProperty(a, "length", { value: 1, writable: true }); return a.length; });
q("arr-len-holes", () => { const a = [1, 2, 3]; Object.defineProperty(a, "length", { value: 5 }); return [a.length, 3 in a]; });
q("arr-len-frozen", () => { let b = [1, 2]; Object.defineProperty(b, "length", { writable: false }); try { b.length = 5; } catch (e) { return e.message; } });
q("arr-len-frozen-idx", () => { const b = [1, 2]; Object.defineProperty(b, "length", { writable: false }); try { b[5] = 1; } catch (e) { return e.message; } });
q("arr-len-frozen-push", () => { const b = [1, 2]; Object.defineProperty(b, "length", { writable: false }); try { b.push(9); } catch (e) { return e.message; } });
q("arr-len-val-after-noW", () => { const b = [1, 2]; Object.defineProperty(b, "length", { writable: false }); try { Object.defineProperty(b, "length", { value: 7 }); } catch (e) { return e.message; } });
q("arr-ro-idx", () => { const c = [1, 2, 3]; Object.defineProperty(c, "1", { value: 9, writable: false, enumerable: true, configurable: false }); try { c[1] = 100; } catch (e) { return e.message; } });
q("arr-ro-del", () => { const c = [1]; Object.defineProperty(c, "0", { value: 9, configurable: false }); try { delete c[0]; } catch (e) { return e.message; } });
q("arr-acc-idx", () => { const c = [1, 2]; Object.defineProperty(c, "0", { get() { return 77; }, configurable: true }); return [c[0], c.length]; });
q("arr-def-grow", () => { const a = []; Object.defineProperty(a, "3", { value: 9, configurable: true, writable: true }); return [a.length, a[3]]; });

// integrity levels: seal and freeze install real bits, so descriptors,
// writes, deletes, growth and enumeration all tell the same truth
q("seal-desc", () => { const o = { a: 1 }; Object.seal(o); return [Object.getOwnPropertyDescriptor(o, "a"), Object.isSealed(o), Object.isExtensible(o)]; });
q("freeze-desc", () => { const o = { a: 1 }; Object.freeze(o); return [Object.getOwnPropertyDescriptor(o, "a"), Object.isFrozen(o), Object.isSealed(o)]; });
q("seal-write", () => { const o = { a: 1 }; Object.seal(o); o.a = 5; return o.a; });
q("seal-add-err", () => { const o = { a: 1 }; Object.seal(o); try { o.b = 2; return "BAD"; } catch (e) { return e.name; } });
q("seal-del-err", () => { const o = { a: 1 }; Object.seal(o); try { delete o.a; return "BAD"; } catch (e) { return e.name; } });
q("freeze-write-err", () => { const o = { a: 1 }; Object.freeze(o); try { o.a = 2; return "BAD"; } catch (e) { return e.name; } });
q("freeze-setter-lives", () => { const o = {}; Object.defineProperty(o, "g", { get() { return 1; }, set(v) { this.hit = v; }, configurable: true }); Object.freeze(o); try { o.g = 7; return "BAD"; } catch (e) { return e.name; } });
q("integrity-primitives", () => [Object.isSealed(1), Object.isFrozen("x"), Object.isExtensible(null), Object.isFrozen(null)]);
q("integrity-empty", () => { const o = {}; Object.preventExtensions(o); return [Object.isSealed(o), Object.isFrozen(o)]; });
q("integrity-partial", () => { const o = { a: 1 }; Object.preventExtensions(o); return [Object.isSealed(o), Object.isFrozen(o)]; });
q("seal-then-freeze", () => { const o = { a: 1 }; Object.seal(o); Object.freeze(o); return [Object.isSealed(o), Object.isFrozen(o)]; });
q("seal-define-new-err", () => { const o = { a: 1 }; Object.seal(o); try { Object.defineProperty(o, "b", { value: 2 }); return "BAD"; } catch (e) { return e.name; } });
q("seal-define-writable-false", () => { const o = { a: 1 }; Object.seal(o); Object.defineProperty(o, "a", { writable: false }); return Object.getOwnPropertyDescriptor(o, "a").writable; });
q("seal-keys-json", () => { const o = { a: 1, b: 2 }; Object.seal(o); return [Object.keys(o), JSON.stringify(o), { ...o }]; });
q("arr-seal", () => { const a = [1, 2]; Object.seal(a); const d = Object.getOwnPropertyDescriptor(a, "0"); return [Object.isSealed(a), Object.isExtensible(a), d, Object.getOwnPropertyDescriptor(a, "length")]; });
q("arr-freeze", () => { const a = [1, 2]; Object.freeze(a); return [Object.isFrozen(a), Object.getOwnPropertyDescriptor(a, "0"), Object.getOwnPropertyDescriptor(a, "length").writable]; });
q("arr-seal-write", () => { const a = [1, 2]; Object.seal(a); a[0] = 9; return a[0]; });
q("arr-seal-push-err", () => { const a = [1, 2]; Object.seal(a); try { a.push(3); return "BAD"; } catch (e) { return e.message; } });
q("arr-seal-del-err", () => { const a = [1]; Object.seal(a); try { delete a[0]; return "BAD"; } catch (e) { return e.message; } });
q("arr-seal-trunc-err", () => { const a = [1, 2, 3]; Object.seal(a); try { a.length = 1; return "BAD"; } catch (e) { return e.message; } });
q("arr-freeze-push-err", () => { const a = [1, 2]; Object.freeze(a); try { a.push(3); return "BAD"; } catch (e) { return e.message; } });
q("arr-freeze-len-err", () => { const a = [1, 2]; Object.freeze(a); try { a.length = 5; return "BAD"; } catch (e) { return e.message; } });
q("arr-prevent-push-err", () => { const a = [1]; Object.preventExtensions(a); try { a.push(2); return "BAD"; } catch (e) { return e.message; } });
q("assign-frozen-err", () => { const t = { a: 1 }; Object.freeze(t); try { Object.assign(t, { a: 2 }); return "BAD"; } catch (e) { return e.message; } });
q("assign-sealed-ok", () => { const t = { a: 1 }; Object.seal(t); Object.assign(t, { a: 2 }); return t.a; });
q("assign-arr", () => { const a = [1]; Object.assign(a, { 0: 9 }); return [a[0], a.length]; });
q("fn-integrity", () => { function f() {} f.x = 1; Object.freeze(f); const errs = []; try { f.x = 2; } catch (e) { errs.push(e.name); } try { f.y = 1; } catch (e) { errs.push(e.name); } try { delete f.x; } catch (e) { errs.push(e.name); } return [Object.isFrozen(f), Object.isSealed(f), Object.isExtensible(f), errs]; });
q("fn-seal-write", () => { function f() {} f.x = 1; Object.seal(f); f.x = 2; return f.x; });
q("freeze-keeps-plain-proto", () => { function F() {} F.prototype = { m() { return 1; } }; Object.freeze(F); return [new F().m(), Object.isFrozen(F)]; });

// own-key order: integer indices ascending, then string keys by
// creation, then symbols — data props and accessors interleaved
q("order-int", () => { const o = {}; o.b = 1; o[2] = 2; o.a = 3; o[1] = 4; o["10"] = 5; return [Object.keys(o), Object.getOwnPropertyNames(o), JSON.stringify(o)]; });
q("order-acc-interleave", () => { const o = { get x() { return 1; }, y: 2 }; const p = {}; Object.defineProperty(p, "a", { value: 1, enumerable: true, writable: true, configurable: true }); Object.defineProperty(p, "b", { get() { return 2; }, enumerable: true, configurable: true }); Object.defineProperty(p, "c", { value: 3, enumerable: true, writable: true, configurable: true }); return [Object.keys(o), Object.keys(p), Object.getOwnPropertyNames(p)]; });
q("order-redefine-keeps-slot", () => { const o = { a: 1, b: 2, c: 3 }; Object.defineProperty(o, "a", { get() { return 9; }, enumerable: true, configurable: true }); Object.defineProperty(o, "a", { value: 4, enumerable: true, writable: true, configurable: true }); return [Object.keys(o), o.a]; });
q("order-edge-keys", () => { const o = {}; o["01"] = 1; o["0"] = 2; o["4294967294"] = 3; o["4294967295"] = 4; o.b = 5; return Object.keys(o); });
q("order-forin-json", () => { const o = {}; o[0] = "z"; o.q = 1; o[1] = "y"; let r = ""; for (const k in o) r += k; return [r, JSON.stringify(o), Object.entries(o)]; });

// class fields are [[DefineOwnProperty]]: a same-named proto accessor
// never intercepts, and the field is an own W|E|C data prop
q("field-vs-getter", () => { class C { get x() { return 1; } x = 5; } return new C().x; });
q("field-vs-setter", () => { class C { set x(v) { this.shadow = v; } x = 7; } const c = new C(); return [c.x, c.shadow]; });
q("field-attrs", () => { class C { a = 1; } const d = Object.getOwnPropertyDescriptor(new C(), "a"); return [d.writable, d.enumerable, d.configurable]; });

console.log(t.join("\n"));
