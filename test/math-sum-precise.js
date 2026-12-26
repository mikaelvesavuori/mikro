'use strict';
/* Math.sumPrecise — the ES2026 profile pin. Byte-pinned.
 * NOTE: node 26 ships this behind --js-sum-precise (V8, in
 * es-262 21.3.2.34); the .expected here is node --js-sum-precise's
 * stdout. Mikro ships it unconditionally (it is spec). */
const p = (l, v) => console.log(l, '=>', v);
const pc = (l, fn) => { try { console.log(l, '=>', fn()); } catch (e) { console.log(l, '=>', e.constructor.name); } };
p('empty is -0', Object.is(Math.sumPrecise([]), -0));
p('basic', 1 + 2 + 3 === Math.sumPrecise([1, 2, 3]));
p('classic', String(Math.sumPrecise([1e20, 0.1, -1e20])));
p('two53', Math.sumPrecise([9007199254740992, 1, -9007199254740992]));
p('add01', String(Math.sumPrecise([0.1, 0.2])));
p('signcancel', String(Math.sumPrecise([1e308, 1, -1e308, 0.1])));
p('minsub', String(Math.sumPrecise([5e-324, 5e-324])));
p('subadd', String(Math.sumPrecise([1e-310, 1e-310, 1e-310, 1e-310, 1e-310])));
p('overflow', String(Math.sumPrecise([1e308, 1e308])));
p('mixed-inf', String(Math.sumPrecise([Infinity, -Infinity])));
p('inf-nan', String(Math.sumPrecise([Infinity, NaN])));
p('nan-inf', String(Math.sumPrecise([NaN, Infinity])));
p('inf-only', String(Math.sumPrecise([Infinity])));
p('-inf', String(Math.sumPrecise([-Infinity])));
p('inf-finite', String(Math.sumPrecise([Infinity, 1])));
p('negs', String(Math.sumPrecise([-0, -0])) !== '0' || Object.is(Math.sumPrecise([-0, -0]), -0));
p('name', Math.sumPrecise.name);
p('this-ignored', Math.sumPrecise.call({ x: 1 }, [1, 1]));
pc('undefined arg', () => Math.sumPrecise(undefined));
pc('null arg', () => Math.sumPrecise(null));
pc('number arg', () => Math.sumPrecise(42));
pc('string arg', () => Math.sumPrecise('abc'));
pc('non-number', () => Math.sumPrecise([1, 'a']));
pc('non-number after nan', () => Math.sumPrecise([NaN, 'a']));
pc('non-number after inf', () => Math.sumPrecise([Infinity, 'x']));
pc('object non-iterable', () => Math.sumPrecise({ length: 2, 0: 1 }));
pc('set sum', () => Math.sumPrecise(new Set([1, 2, 3])));
/* iterator-protocol laws */
p('non-number close', (function () { let c = 0; const it = { [Symbol.iterator]() { return this; }, i: 0, next() { this.i++; if (this.i === 1) return { done: false, value: 'x' }; return { done: true, value: undefined }; }, return() { c++; return { done: true }; } }; try { Math.sumPrecise(it); return 'no-throw'; } catch (e) { return e.constructor.name + ' closed:' + c; } })());
p('value-getter no close', (function () { let c = 0; const it = { [Symbol.iterator]() { return this; }, next() { return { done: false, get value() { throw new Error('vboom'); } }; }, return() { c++; return { done: true }; } }; try { Math.sumPrecise(it); return 'no-throw'; } catch (e) { return e.message + ' closed:' + c; } })());
p('next-throw no close', (function () { let c = 0; const it = { [Symbol.iterator]() { return this; }, next() { throw new Error('nboom'); }, return() { c++; return { done: true }; } }; try { Math.sumPrecise(it); return 'no-throw'; } catch (e) { return e.message + ' closed:' + c; } })());
p('done-getter no close', (function () { let c = 0; const it = { [Symbol.iterator]() { return this; }, next() { return { done: false, get done() { throw new Error('doneboom'); } }; }, return() { c++; return { done: true }; } }; try { Math.sumPrecise(it); return 'no-throw'; } catch (e) { return e.message + ' closed:' + c; } })());
console.log('sumPrecise: ok');
