/* generators — the resumable-frame tier. The function-star, method and expression forms compile; the
 * call mints a face object (next, return, throw and @@iterator live on
 * the one shared Generator prototype); the body runs only from the
 * driver. next(v) injects across the suspension; throw() rides the
 * handler machinery (the body's own try/catch sees it, a done
 * generator rethrows at the caller); return() enters the per-yield
 * return thunk so finallys flush — a yield inside the finally re-parks
 * the whole frame chain (the multi-frame capture). yield-star
 * delegates to driver state: next, return and throw are forwarded
 * into the delegate (the fwd and fwdthrow laws), and the delegate's
 * return value flows to the yield-star expression. Byte-diffed
 * against the Node 26 oracle. */

// 1. sequence + done aftermath (the injected arg past done is chaff)
function* g1() { yield 1; yield 2; }
const it1 = g1();
console.log("seq:", JSON.stringify(it1.next()), JSON.stringify(it1.next()),
            JSON.stringify(it1.next()), JSON.stringify(it1.next("chaff")));

// 2. two-way yields: next(v) injects at the await point
function* g2() { const a = yield 1; const b = yield a * 2; return [a, b]; }
const it2 = g2();
it2.next();
console.log("twoway:", JSON.stringify(it2.next(10)), JSON.stringify(it2.next(100)));

// 3. naked yield
function* g3() { yield; yield undefined; }
console.log("naked:", JSON.stringify([...g3()].map((v) => v === undefined ? "u" : v)));

// 4. yield*: array, string, custom carrier, generator-with-return
function* g4a() { yield* [1, 2, 3]; }
function* g4b() { yield* "ab"; }
function* inner() { yield 9; return 42; }
function* g4c() { const rv = yield* inner(); yield rv; }
const custom = { [Symbol.iterator]() { let i = 0; return { next: () => ({ value: i, done: ++i > 2 }) }; } };
function* g4d() { yield* custom; }
console.log("star-arr:", JSON.stringify([...g4a()]));
console.log("star-str:", JSON.stringify([...g4b()]));
console.log("star-ret:", JSON.stringify([...g4c()]));
console.log("star-custom:", JSON.stringify([...g4d()]));

// 5. return() closes; the arg rides done; post-done next is undefined
function* g5() { yield 1; yield 2; }
const it5 = g5();
it5.next();
console.log("return:", JSON.stringify(it5.return("stop")));
console.log("return-after:", JSON.stringify(it5.next()));

// 6. return() crosses finally; a yield inside the finally re-parks and
// the pending value evaporates (node's ret-fin law)
let finRan = "";
function* g6() { try { yield 1; } finally { finRan = "ran"; yield 99; } }
const it6 = g6();
it6.next();
console.log("ret-fin:", JSON.stringify(it6.return(7)), "fin=" + finRan);

// 7. throw() lands at the yield point (the body's catch); uncaught it
// escapes the .throw caller; done: rethrows at the caller
function* g7() { try { yield 1; } catch (e) { yield "caught:" + e; } }
const it7 = g7();
it7.next();
console.log("throw:", JSON.stringify(it7.throw("boom")));
function* g8() { yield 1; }
const it8 = g8();
it8.next();
try { it8.throw(new TypeError("x")); } catch (e) { console.log("throw-uncaught:", e.constructor.name + ":" + e.message); }
function* g9() { yield 1; }
const it9 = g9();
it9.next(); it9.next();
try { it9.throw(new Error("late")); } catch (e) { console.log("throw-done:", "rethrows:" + e.message); }
console.log("return-done:", JSON.stringify(it9.return("fin")));

// 8. return()/throw() before the first next: the body never runs
function* g10a() { console.log("never"); yield 1; }
console.log("ret-start:", JSON.stringify(g10a().return("early")));
const it10b = g10a();
try { it10b.throw(new Error("pre")); } catch (e) { console.log("throw-start:", e.message); }

// 9. for-of drives; break closes via return() once; completion never
let closes = 0;
function* gdriver() { try { yield 1; yield 2; yield 3; } finally { closes++; } }
for (const v of gdriver()) { if (v === 2) break; }
console.log("forof-break:", "closes=" + closes);
for (const v of gdriver()) { }
console.log("forof-complete:", "closes=" + closes);
let acc = "";
for (const v of gdriver()) acc += v;
console.log("forof-value:", acc);

// 10. yield* forwarding: return() crosses into the delegate (its finally
// runs; the answer pipes out), throw() lands in the delegate's catch
function* iFwd() { try { yield 1; yield 2; } finally { console.log("inner-finally"); } }
function* oFwd() { yield* iFwd(); }
const itF = oFwd();
console.log("fwd-first:", JSON.stringify(itF.next()));
console.log("fwd-ret:", JSON.stringify(itF.return("ow")));
function* iCatch() { try { yield 1; } catch (e) { yield "del-caught:" + e; } }
function* oCatch() { try { yield* iCatch(); } catch (e) { yield "outer:" + e; } }
const itC = oCatch();
itC.next();
console.log("fwd-throw:", JSON.stringify(itC.throw("zap")));

// 11. the shared prototype identities
function* g11() { yield 1; }
const gi = g11();
console.log("proto-next:", gi.next === Object.getPrototypeOf(gi).next ? "same" : "split");
console.log("self-iter:", gi[Symbol.iterator]() === gi ? "self" : "split");
console.log("own-names:", JSON.stringify(Object.getOwnPropertyNames(gi)));

// 12. methods everywhere: object literal, class instance + static
const o12 = { *m() { yield "om"; } };
class C12 { *im() { yield "cim"; } static *sm() { yield "csm"; } }
console.log("obj-method:", JSON.stringify([...o12.m()]));
console.log("cls-method:", JSON.stringify([...new C12().im()]));
console.log("cls-static:", JSON.stringify([...C12.sm()]));

// 13. operand forms: bare statement comma, parenthesized arithmetic
function* g13() { yield 1, 5; }
console.log("comma:", JSON.stringify([...g13()]));
function* g13b() { const a = (yield 2) + 100; yield a; }
const it13b = g13b(); it13b.next();
console.log("paren-arith:", JSON.stringify(it13b.next(50)));

// 14. nested delegation + the consumers riding 's protocol
function* src14() { yield 1; yield 2; }
function* g14() { yield* src14(); yield* src14(); }
console.log("nested:", JSON.stringify([...g14()]));
console.log("spread-arg:", JSON.stringify(Math.max(...src14())));
console.log("from:", JSON.stringify(Array.from(src14())));
console.log("set-ctor:", JSON.stringify([...new Set(src14())]));
let combRows = [];
Promise.all(Array.from(g1())).then((v) => combRows.push("all2:" + JSON.stringify(v)));
setTimeout(() => console.log(combRows.join(" | ")), 5);

// 15. the render surface: marker, toString tag, typeof
console.log("console-face:", gi);
console.log("tag:", String(gi));
console.log("typeof-face:", typeof gi);

// 16. declared async star shapes mint real async generators
// (test/async-generators.js carries the laws)
console.log("star-shapes:", "real (see test/async-generators.js)");

// 17. the anonymous generator expression mints the face: the call
// site peeks the star and sends the genKind
{
  const anon = function* () { yield "anon"; };
  const ref = function* () { yield 42; };
  console.log("anon-expr:", anon().next().value,
              JSON.stringify(ref(42).next()));
}
