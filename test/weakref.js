/* WeakRef and FinalizationRegistry — the weak-edges
 * tier. Targets must be weak-keyable (every boxed kind plus plain
 * symbols — the registered ones refuse, the ES2021 law); deref answers
 * the target while it lives, undefined once the GC collects it (the
 * durable rows here never depend on collection timing — the delivery
 * and deref-after-death laws are probed under MIKRO_GC_EAGER and the
 * t262 gc-rows stay SKIP_FLAG). The error texts match node
 * byte-for-byte — the rows print e.message. Byte-diffed against the
 * Node 26 oracle. */

// 1. the constructor refusals — exact texts
try { new WeakRef(42); } catch (e) { console.log("wr-num:", e.message); }
try { new WeakRef(null); } catch (e) { console.log("wr-null:", e.message); }
try { new WeakRef(); } catch (e) { console.log("wr-none:", e.message); }
try { new WeakRef(Symbol.for("x")); } catch (e) { console.log("wr-regsym:", e.message); }
try { WeakRef({}); } catch (e) { console.log("wr-bare:", e.message); }

// 2. plain symbols are targets (ES2021); live deref is identity
const sym = Symbol("s");
console.log("wr-sym:", typeof new WeakRef(sym).deref());
const o = { a: 1 };
const wr = new WeakRef(o);
console.log("deref-live:", wr.deref() === o, JSON.stringify(wr.deref()));
console.log("deref-of-wr:", typeof new WeakRef(wr).deref());
console.log("deref-fn:", typeof new WeakRef(() => 1).deref());

// 3. FinalizationRegistry construction laws
try { new FinalizationRegistry(); } catch (e) { console.log("fr-none:", e.message); }
try { new FinalizationRegistry(1); } catch (e) { console.log("fr-num:", e.message); }
const fr = new FinalizationRegistry(() => {}, 99);
console.log("fr-extra:", "ignored-ok");

// 4. register/unregister bookkeeping (no collection dependence)
const fr2 = new FinalizationRegistry(() => {});
try { fr2.register(42, "h"); } catch (e) { console.log("reg-num:", e.message); }
try { fr2.register(); } catch (e) { console.log("reg-none:", e.message); }
try { fr2.register({}, "h", 42); } catch (e) { console.log("tok-num:", e.message); }
try { fr2.register({}, "h", null); } catch (e) { console.log("tok-null:", e.message); }
const tok = { t: 1 };
console.log("register-ret:", fr2.register({ made: 1 }, "held1", tok));
fr2.register({ made: 2 }, "held2", tok);
console.log("unregister-hit:", fr2.unregister(tok));
console.log("unregister-miss:", fr2.unregister({}));
try { fr2.unregister(); } catch (e) { console.log("unreg-none:", e.message); }

// 5. token === target is legal; a registry's own register keeps rows
const tt = {};
const fr3 = new FinalizationRegistry(() => {});
fr3.register(tt, "self", tt);
console.log("self-token:", fr3.unregister(tt));

// 6. identity surfaces: tags, faces, prototype shapes
console.log("wr-tag:", Object.prototype.toString.call(wr));
console.log("fr-tag:", Object.prototype.toString.call(fr));
console.log("wr-str:", String(wr));
console.log("fr-str:", String(fr));
console.log("wr-console:", wr);
console.log("fr-console:", fr);
console.log("wr-own:", JSON.stringify(Object.getOwnPropertyNames(wr)));
console.log("wr-proto:", JSON.stringify(Object.getOwnPropertyNames(Object.getPrototypeOf(wr))));
console.log("fr-proto:", JSON.stringify(Object.getOwnPropertyNames(Object.getPrototypeOf(fr))));
console.log("wr-ctor:", wr.constructor === WeakRef, fr.constructor === FinalizationRegistry);
console.log("wr-inst:", wr instanceof WeakRef, fr instanceof FinalizationRegistry);
console.log("deref-recv:");
try { Object.getPrototypeOf(wr).deref.call({}); } catch (e) { console.log("  ", e.message); }

// 7. the weak containers' bracket tags (the fix — the shared
// Map face once printed [object Map] for WeakMaps)
console.log("wm-tag:", Object.prototype.toString.call(new WeakMap()));
console.log("ws-tag:", Object.prototype.toString.call(new WeakSet()));
console.log("wm-console:", new WeakMap([[{}, 1]]));

// 8. nothing synchronizes: a just-registered target delivers nothing
let fired = 0;
const fr4 = new FinalizationRegistry(() => { fired++; });
{ const tmp = { x: 1 }; fr4.register(tmp, "h4"); }
console.log("no-sync-delivery:", fired === 0);
