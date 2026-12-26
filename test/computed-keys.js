'use strict';
/* Computed property keys : yield-identifiable computed names
 * ride the enclosing generator; ToPropertyKey runs at the key position,
 * before the value — the pair mint must not defer it past the value's
 * side effects. Byte-pinned. */
const t = (l, fn) => { try { console.log(l, '=>', String(fn())); } catch (e) { console.log(l, 'threw', e.constructor.name + ':', e.message); } };
const log = [];
function* g() {
  const obj = { get [yield]() { return 'getv'; }, [yield]: 'val' };
  return obj;
}
const it = g();
console.log('step1:', JSON.stringify(it.next()));
console.log('step2:', JSON.stringify(it.next('k1')));
console.log('step3:', JSON.stringify(it.next('k2')));
var value = 'bad';
var obj = { [{ toString() { log.push('KEY'); value = 'ok'; return 'p'; } }]: (function() { log.push('VAL'); return value; }()) };
console.log('order:', log.join(','), 'obj.p:', obj.p);
var o2 = { [{ toString() { return 'm'; } }]() { return 'fn'; } };
console.log('method:', o2.m());
var o3 = { get [{ toString() { return 'g'; } }]() { return 'getval'; } };
console.log('accessor:', o3.g);
var o4 = { [{ valueOf() { return 'v42'; } }]: 'v' };
console.log('valueOf key:', o4.v42);
var sym = Symbol('s');
var o5 = { [sym]: 'sv' };
console.log('symbol key:', o5[sym]);
t('abrupt key', () => { const o6 = { [{ toString() { throw new RangeError('aboom'); } }]: 'never' }; return o6; });
console.log('computed-keys ok');
