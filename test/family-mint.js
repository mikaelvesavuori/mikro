'use strict';
// — the zero-argument CreateDynamicFunction mint:
// %GeneratorFunction%/%AsyncGeneratorFunction%/%AsyncFunction% with no
// arguments spec-compile an empty body — no source is evaluated, so the
// eval-family refusal does not apply. Any argument keeps the loud refusal.
const GF = Object.getPrototypeOf(function*(){}).constructor;
const AGF = Object.getPrototypeOf(async function*(){}).constructor;
const AF = Object.getPrototypeOf(async function(){}).constructor;
const g = GF();
console.log('gen name:', g.name, 'len:', g.length);
const i = g();
console.log('gen next:', JSON.stringify(i.next()));
console.log('fresh identity:', g !== GF());
console.log('instanceof:', g instanceof GF);
console.log('proto shared:', Object.getPrototypeOf(g.prototype) === Object.getPrototypeOf(function*(){}).prototype);
console.log('inst proto:', Object.getPrototypeOf(i) === g.prototype);
console.log('gen toString:', JSON.stringify(String(g)));
try { new g(); console.log('new g: NO THROW'); } catch (e) { console.log('new g:', e.constructor.name); }
try { new (GF())(); console.log('new minted: NO THROW'); } catch (e) { console.log('new minted:', e.constructor.name); }
const ag = AGF();
console.log('agen name:', ag.name, 'len:', ag.length, 'instanceof:', ag instanceof AGF);
console.log('agen toString:', JSON.stringify(String(ag)));
const ai = ag();
(async () => {
  console.log('agen next:', JSON.stringify(await ai.next()));
  console.log('af call:', await a());
})();
const a = AF();
console.log('af name:', a.name, 'len:', a.length, 'instanceof:', a instanceof AF);
console.log('af toString:', JSON.stringify(String(a)));
// any argument keeps the eval-family loud refusal (mikro hard edge —
// deliberately not byte-pinned here; covered by the t262 boundary rows
// invoked-as-function-single-argument / invoked-as-function-multiple-arguments)

// ordinary generators still work and stay distinct
const o = function*(){};
console.log('ordinary:', typeof o, o.name);
